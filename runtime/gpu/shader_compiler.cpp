// Runtime HLSL -> DXIL compilation for the native renderer (DXC, loaded dynamically from
// dxcompiler.dll next to the executable), with a disk cache (<exe dir>/cache/shaders).
#include "shader_compiler.h"
#include "../common.h"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <regex>
#include <sstream>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wrl/client.h>
#include "../../tools/XenosRecomp/thirdparty/dxc-bin/inc/dxcapi.h"

#define XXH_INLINE_ALL
#include "../../tools/XenosRecomp/thirdparty/xxHash/xxhash.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace rt::gpu
{
    // Bump when the source injection below changes (invalidates build/cache/shaders).
    constexpr uint64_t kInjectionVersion = 0x1000000000000004ull;

    namespace
    {
        std::mutex s_mutex;
        bool s_initialized = false;
        ComPtr<IDxcCompiler3> s_compiler;
        ComPtr<IDxcUtils> s_utils;
        fs::path s_exeDir, s_cacheDir, s_hlslDir;
        std::unordered_map<uint64_t, std::shared_ptr<const std::vector<uint8_t>>> s_memoryCache;

        bool Initialize()
        {
            if (s_initialized)
                return s_compiler != nullptr;
            s_initialized = true;
            wchar_t path[MAX_PATH];
            DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
            s_exeDir = fs::path(std::wstring(path, length)).parent_path();
            s_cacheDir = s_exeDir / "cache" / "shaders";
            std::error_code ec;
            fs::create_directories(s_cacheDir, ec);
            // shaders_pc/hlsl: next to the executable (packaged) or in the source tree.
            for (fs::path candidate : { s_exeDir / "shaders_pc" / "hlsl", s_exeDir.parent_path() / "shaders_pc" / "hlsl" })
                if (fs::exists(candidate, ec))
                {
                    s_hlslDir = candidate;
                    break;
                }
            HMODULE dxc = LoadLibraryW((s_exeDir / "dxcompiler.dll").c_str());
            if (!dxc)
            {
                LOGE("[gpu] dxcompiler.dll not found next to the executable");
                return false;
            }
            auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dxc, "DxcCreateInstance"));
            if (!create || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&s_compiler))) ||
                FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&s_utils))))
            {
                LOGE("[gpu] DXC initialization failed");
                s_compiler.Reset();
                return false;
            }
            LOGI("[gpu] DXC ready, HLSL from %s", s_hlslDir.string().c_str());
            return true;
        }

        bool ReadFile(const fs::path& path, std::string& out)
        {
            std::ifstream f(path, std::ios::binary);
            if (!f)
                return false;
            std::ostringstream ss;
            ss << f.rdbuf();
            out = ss.str();
            return true;
        }

        // Called with the mutex held.
        std::shared_ptr<const std::vector<uint8_t>> CompileLocked(std::string source, bool pixel, uint32_t specConstants, uint64_t key)
        {
            auto memory = s_memoryCache.find(key);
            if (memory != s_memoryCache.end())
                return memory->second;

            char name[64];
            snprintf(name, sizeof(name), "%016llX.dxil", (unsigned long long)key);
            fs::path cached = s_cacheDir / name;
            std::string blob;
            if (ReadFile(cached, blob) && !blob.empty())
            {
                auto result = std::make_shared<const std::vector<uint8_t>>(blob.begin(), blob.end());
                s_memoryCache[key] = result;
                return result;
            }

            // Native renderer: the vertex shader applies the full Xenos viewport transform
            // (g_NdcScale/g_NdcOffset, computed from PA_CL_VPORT_* etc.) instead of only the
            // half-pixel offset, so screen-space vertices and window offsets work.
            {
                const std::string from = "float g_AlphaThreshold : packoffset(c17.x);";
                size_t at = source.find(from);
                if (at != std::string::npos)
                    source.replace(at, from.size(), from + " float4 g_NdcScale : packoffset(c18); float4 g_NdcOffset : packoffset(c19); float4 g_PixelScale : packoffset(c20);");
                const std::string pos = "oPos.xy += g_HalfPixelOffset * oPos.w;";
                for (size_t p = source.find(pos); p != std::string::npos; p = source.find(pos, p))
                    source.replace(p, pos.size(), "oPos.xyz = oPos.xyz * g_NdcScale.xyz + g_NdcOffset.xyz * oPos.w;");
                // Pixel shader param gen: position in guest pixels (host targets are sample grids). At an
                // internal scale S (g_PixelScale.zw) the position moves in 1/S steps, centred in each guest
                // pixel (S = 1: floor, as the console).
                const std::string vpos = "float4((iPos.xy - 0.5) * float2(";
                const std::string scaledPos = "float4(((floor(iPos.xy * g_PixelScale.xy * g_PixelScale.zw) + 0.5) / g_PixelScale.zw - 0.5) * float2(";
                for (size_t p = source.find(vpos); p != std::string::npos; p = source.find(vpos, p + scaledPos.size()))
                    source.replace(p, vpos.size(), scaledPos);
            }
            // Internal resolution: textures resolved at a scale carry it in bits 20+ of the descriptor index
            // (x4 units, renderer.cpp GetTexture). Strip it for the heap and report console-size dimensions, so
            // texel offsets, bilinear weights and bicubic taps stay in console texels.
            {
                auto replaceAll = [&](const std::string& from, const std::string& to) {
                    for (size_t p = source.find(from); p != std::string::npos; p = source.find(from, p + to.size()))
                        source.replace(p, from.size(), to);
                };
                const std::string anchor = "uint2 getTexture2DDimensions(Texture2D<float4> texture)";
                size_t at = source.find(anchor);
                if (at != std::string::npos)
                {
                    source.insert(at, "float2 TexDims(Texture2D<float4> t, uint i) { uint2 d; t.GetDimensions(d.x, d.y); uint s = i >> 20;"
                                      " return s ? float2(d) * 4.0 / float(s) : float2(d); }\n");
                    replaceAll("g_Texture2DDescriptorHeap[resourceDescriptorIndex]", "g_Texture2DDescriptorHeap[resourceDescriptorIndex & 0xFFFFFu]");
                    replaceAll("getTexture2DDimensions(g_Texture2DDescriptorHeap[resourceDescriptorIndex & 0xFFFFFu])",
                               "TexDims(g_Texture2DDescriptorHeap[resourceDescriptorIndex & 0xFFFFFu], resourceDescriptorIndex)");
                    replaceAll("getTexture2DDimensions(texture)", "TexDims(texture, resourceDescriptorIndex)");
                }
            }
            // Control-flow loop guard: XenosRecomp emits Xenos jumps as `while (true) { switch (pc) ... }`,
            // and a loop such as "for each light" only ends when a game constant says so (e.g. the light
            // count vs a counter). With a garbage/huge/infinite constant in a frame the GPU spins until
            // Windows resets the driver (device removed, picture frozen). Xenos loops run at most 255
            // iterations, so cap the jumps well above anything real.
            for (size_t p = source.find("while (true)"); p != std::string::npos; p = source.find("while (true)", p + 1))
            {
                size_t brace = source.find('{', p);
                if (brace == std::string::npos)
                    break;
                source.insert(brace + 1, " if (++g_LoopGuard > 4096u) break;");
                source.insert(p, "uint g_LoopGuard = 0u; ");
                p += strlen("uint g_LoopGuard = 0u; ");
            }
            // Specialization constants: bake the value instead of linking a DXIL library.
            char spec[96];
            snprintf(spec, sizeof(spec), "uint g_SpecConstants() { return %uu; }", specConstants);
            size_t declaration = source.find("uint g_SpecConstants();");
            if (declaration != std::string::npos)
                source.replace(declaration, strlen("uint g_SpecConstants();"), spec);

            const wchar_t* args[] = {
                L"-T", pixel ? L"ps_6_0" : L"vs_6_0",
                L"-E", L"main",
                L"-HV", L"2021",
                L"-all-resources-bound",
                L"-Qstrip_debug",
                L"-Qstrip_reflect",
                L"-DUNLEASHED_RECOMP",
                L"-O3",
                L"-Wno-ignored-attributes",
            };
            DxcBuffer buffer = { source.data(), source.size(), DXC_CP_UTF8 };
            ComPtr<IDxcResult> result;
            if (FAILED(s_compiler->Compile(&buffer, args, UINT32(std::size(args)), nullptr, IID_PPV_ARGS(&result))))
                return nullptr;
            HRESULT status;
            result->GetStatus(&status);
            if (FAILED(status))
            {
                ComPtr<IDxcBlobUtf8> errors;
                result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
                LOGE("[gpu] shader compilation failed (%016llX): %.600s", (unsigned long long)key,
                     errors ? errors->GetStringPointer() : "?");
                s_memoryCache[key] = nullptr;
                return nullptr;
            }
            ComPtr<IDxcBlob> object;
            result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
            auto bytes = static_cast<const uint8_t*>(object->GetBufferPointer());
            auto dxil = std::make_shared<const std::vector<uint8_t>>(bytes, bytes + object->GetBufferSize());
            std::ofstream(cached, std::ios::binary).write(reinterpret_cast<const char*>(dxil->data()), std::streamsize(dxil->size()));
            s_memoryCache[key] = dxil;
            return dxil;
        }
    }

    std::shared_ptr<const std::vector<uint8_t>> CompileContainerShader(uint64_t containerHash, bool pixel, uint32_t specConstants)
    {
        std::lock_guard lock(s_mutex);
        if (!Initialize() || s_hlslDir.empty())
            return nullptr;
        uint64_t key = XXH3_64bits_withSeed(&containerHash, sizeof(containerHash), (uint64_t(specConstants) << 1) | (pixel ? 1 : 0)) ^ kInjectionVersion;
        if (s_memoryCache.count(key))
            return s_memoryCache[key];
        char name[64];
        snprintf(name, sizeof(name), "%016llX.%s.hlsl", (unsigned long long)containerHash, pixel ? "ps" : "vs");
        std::string source;
        if (!ReadFile(s_hlslDir / name, source))
        {
            LOGW("[gpu] no HLSL for shader %s", name);
            s_memoryCache[key] = nullptr;
            return nullptr;
        }
        return CompileLocked(std::move(source), pixel, specConstants, key);
    }

    uint32_t SamplerMaskFromHlsl(const std::string& hlsl)
    {
        // Declarations in the SharedConstants cbuffer:
        //   uint <name>_Texture2DDescriptorIndex : packoffset(c<N>.<x|y|z|w>);  (2D: c0..c3)
        // Only samplers the shader body actually uses (raw translations declare all 16).
        static const std::regex declaration(R"((\w+)_Texture2DDescriptorIndex : packoffset\(c(\d+)\.([xyzw])\))");
        size_t body = hlsl.find("void main(");
        std::string code = body == std::string::npos ? hlsl : hlsl.substr(body);
        uint32_t mask = 0;
        for (auto it = std::sregex_iterator(hlsl.begin(), hlsl.end(), declaration); it != std::sregex_iterator(); ++it)
        {
            std::string name = (*it)[1].str();
            if (code.find(name + "_Texture") == std::string::npos)
                continue;
            uint32_t c = uint32_t(std::stoul((*it)[2].str()));
            uint32_t component = uint32_t(std::string("xyzw").find((*it)[3].str()[0]));
            uint32_t slot = c * 4 + component;
            if (slot < 32)
                mask |= 1u << slot;
        }
        return mask;
    }

    uint32_t ContainerSamplerMask(uint64_t containerHash, bool pixel)
    {
        static std::mutex m;
        static std::unordered_map<uint64_t, uint32_t> cache;
        uint64_t key = containerHash ^ (pixel ? 1 : 0);
        {
            std::lock_guard lock(m);
            auto it = cache.find(key);
            if (it != cache.end())
                return it->second;
        }
        std::string source;
        {
            std::lock_guard lock(s_mutex);
            Initialize();
            char name[64];
            snprintf(name, sizeof(name), "%016llX.%s.hlsl", (unsigned long long)containerHash, pixel ? "ps" : "vs");
            ReadFile(s_hlslDir / name, source);
        }
        uint32_t mask = SamplerMaskFromHlsl(source);
        std::lock_guard lock(m);
        cache[key] = mask;
        return mask;
    }

    std::shared_ptr<const std::vector<uint8_t>> CompileHlslProfile(const std::string& source, const wchar_t* profile, const wchar_t* hlslVersion)
    {
        std::lock_guard lock(s_mutex);
        if (!Initialize())
            return nullptr;
        const wchar_t* args[] = { L"-T", profile, L"-E", L"main", L"-HV", hlslVersion, L"-O3", L"-Qstrip_debug" };
        DxcBuffer buffer = { source.data(), source.size(), DXC_CP_UTF8 };
        ComPtr<IDxcResult> result;
        if (FAILED(s_compiler->Compile(&buffer, args, UINT32(std::size(args)), nullptr, IID_PPV_ARGS(&result))))
            return nullptr;
        HRESULT status;
        result->GetStatus(&status);
        if (FAILED(status))
        {
            ComPtr<IDxcBlobUtf8> errors;
            result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
            LOGE("[gpu] HLSL compilation failed: %.600s", errors ? errors->GetStringPointer() : "?");
            return nullptr;
        }
        ComPtr<IDxcBlob> object;
        result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
        auto bytes = static_cast<const uint8_t*>(object->GetBufferPointer());
        return std::make_shared<const std::vector<uint8_t>>(bytes, bytes + object->GetBufferSize());
    }

    std::shared_ptr<const std::vector<uint8_t>> CompileHlsl(const std::string& source, bool pixel, uint32_t specConstants)
    {
        std::lock_guard lock(s_mutex);
        if (!Initialize())
            return nullptr;
        uint64_t key = XXH3_64bits_withSeed(source.data(), source.size(), (uint64_t(specConstants) << 1) | (pixel ? 1 : 0)) ^ kInjectionVersion;
        return CompileLocked(source, pixel, specConstants, key);
    }
}
