// Maps the title's shader microcode in GPU memory to the original D3D shader containers, whose
// translations XenosRecomp produced offline (shaders_pc/, named by XXH3 of the container).
//
// D3D CreatePixelShader (sub_82653768) / CreateVertexShader (sub_826539D8) take a container
// (flags 0x102A11xx, virtual part followed by the physical part = microcode), allocate a shader
// object (pixel: 0x28-byte header, microcode pointer at +0x18; vertex: 0x368-byte header,
// microcode pointer at +0x20) and copy the microcode to physical memory. The command processor
// later loads microcode by physical address (IM_LOAD), which is looked up here.
#include "shader_registry.h"
#include "gpu.h"
#include "../common.h"
#include "../memory.h"

#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#define XXH_INLINE_ALL
#include "../../tools/XenosRecomp/thirdparty/xxHash/xxhash.h"

namespace rt::gpu
{
    namespace
    {
        std::mutex s_mutex;
        std::unordered_map<uint32_t, ShaderInfo> s_byPhysical; // physical address -> info
        // Vertex shaders by microcode size (for matching the patched copies D3D embeds in the
        // command buffer with IM_LOAD_IMMEDIATE).
        struct VertexEntry { ShaderInfo info; uint32_t microcode; };
        std::unordered_map<uint32_t, std::vector<VertexEntry>> s_vertexBySize;
        std::unordered_map<uint64_t, std::pair<bool, ShaderInfo>> s_immediateCache;
        std::unordered_map<uint64_t, std::unique_ptr<ContainerMeta>> s_meta;

        void Register(uint32_t container, uint32_t object, uint32_t microcodeField, bool pixel)
        {
            if (!object)
                return;
            uint32_t virtualSize = r32(container + 4), physicalSize = r32(container + 8);
            uint64_t hash = XXH3_64bits(g2h<void>(container), size_t(virtualSize) + physicalSize);
            uint32_t microcode = r32(object + microcodeField);
            ShaderInfo info{ hash, pixel, physicalSize / 4, container };
            auto meta = std::make_unique<ContainerMeta>();
            uint32_t shader = container + r32(container + 24);
            uint32_t interpolatorCount = (r32(shader + 0x14) >> 5) & 0x1F;
            if (pixel)
            {
                for (uint32_t i = 0; i < interpolatorCount; i++)
                    meta->interpolators.push_back(r32(shader + 0x20 + 4 * i));
            }
            else
            {
                uint32_t field18 = r32(shader + 0x18), count = r32(shader + 0x1C);
                uint32_t code = container + virtualSize + r32(shader);
                uint32_t codeDwords = r32(shader + 4) / 4;
                for (uint32_t i = 0; i < count && i < 64; i++)
                {
                    uint32_t element = r32(shader + 0x24 + 4 * (field18 + i));
                    meta->vertexElements.push_back(element);
                    uint32_t address = element & 0xFFF, fetch = 0;
                    if (address * 3 + 2 < codeDwords)
                    {
                        uint32_t w0 = r32(code + 12 * address), w1 = r32(code + 12 * address + 4);
                        if ((w0 & 0x1F) == 0) // vfetch
                            fetch = ((w0 >> 12) & 0x3F) | ((w1 & 0xFFF) << 8) | 0x80000000u;
                    }
                    meta->vertexElementFetch.push_back(fetch);
                }
                for (uint32_t i = 0; i < interpolatorCount; i++)
                    meta->interpolators.push_back(r32(shader + 0x24 + 4 * (field18 + count + i)));
            }
            std::lock_guard lock(s_mutex);
            if (!s_meta.count(hash))
                s_meta[hash] = std::move(meta);
            s_byPhysical[microcode & 0x1FFFFFFF] = info;
            if (!pixel)
                s_vertexBySize[info.microcodeDwords].push_back({ info, microcode });
        }
    }

    bool LookupShader(uint32_t physical, ShaderInfo& out)
    {
        std::lock_guard lock(s_mutex);
        auto it = s_byPhysical.find(physical & 0x1FFFFFFF);
        if (it == s_byPhysical.end())
            return false;
        out = it->second;
        return true;
    }

    bool MatchImmediateVertexShader(const uint32_t* code, uint32_t dwords, uint64_t codeHash, ShaderInfo& out)
    {
        std::lock_guard lock(s_mutex);
        auto cached = s_immediateCache.find(codeHash);
        if (cached != s_immediateCache.end())
        {
            out = cached->second.second;
            return cached->second.first;
        }
        // Closest registered vertex shader of the same size: D3D only rewrites the vertex fetch
        // instructions (fetch constant, offset, stride, format) when binding the declaration.
        const VertexEntry* best = nullptr;
        uint32_t bestDiff = UINT32_MAX;
        auto it = s_vertexBySize.find(dwords);
        if (it != s_vertexBySize.end())
            for (const VertexEntry& e : it->second)
            {
                uint32_t diff = 0;
                for (uint32_t i = 0; i < dwords && diff < bestDiff; i++)
                    diff += r32(e.microcode + 4 * i) != code[i];
                if (diff < bestDiff)
                {
                    bestDiff = diff;
                    best = &e;
                }
            }
        // Accept up to ~1/4 differing dwords (vertex fetches are 3 dwords each, ALU code is larger).
        bool ok = best && bestDiff <= dwords / 4;
        if (ok)
            out = best->info;
        s_immediateCache[codeHash] = { ok, ok ? best->info : ShaderInfo{} };
        LOGI("[gpu] immediate vertex shader %016llX (%u dwords): %s %016llX (%u dwords differ)",
             (unsigned long long)codeHash, dwords, ok ? "matched" : "NO MATCH, closest",
             best ? (unsigned long long)best->info.hash : 0ull, best ? bestDiff : 0u);
        return ok;
    }

    const ContainerMeta* GetContainerMeta(uint64_t hash)
    {
        std::lock_guard lock(s_mutex);
        auto it = s_meta.find(hash);
        return it == s_meta.end() ? nullptr : it->second.get();
    }

    size_t RegisteredShaderCount()
    {
        std::lock_guard lock(s_mutex);
        return s_byPhysical.size();
    }
}

extern "C" PPC_FUNC(__imp__sub_82653768); // D3D CreatePixelShader(container) -> object
extern "C" PPC_FUNC(__imp__sub_826539D8); // D3D CreateVertexShader(container) -> object

PPC_FUNC(sub_82653768)
{
    uint32_t container = ctx.r3.u32;
    __imp__sub_82653768(ctx, base);
    rt::gpu::Register(container, ctx.r3.u32, 0x18, true);
}

PPC_FUNC(sub_826539D8)
{
    uint32_t container = ctx.r3.u32;
    __imp__sub_826539D8(ctx, base);
    rt::gpu::Register(container, ctx.r3.u32, 0x20, false);
}
