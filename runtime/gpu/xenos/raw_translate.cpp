// Translates raw Xenos shader microcode (no D3D container: D3D/engine-internal shaders the title
// loads with IM_LOAD_IMMEDIATE) by wrapping it in a synthetic container and running XenosRecomp's
// ShaderRecompiler. Compiled as part of XenosRecompCore (XenosRecomp's pch/headers).
//
// Synthetic metadata:
//   constants  - one float4 array g_C covering c0..c255 (vertex) / c0..c223 (pixel), samplers
//                s0..s15, bool constants b0..b31;
//   vertex     - one vertex element per vertex fetch address (TEXCOORD0.. in fetch order), found
//                by a first pass that reports undeclared fetches;
//   interpolators - by register: VS export oN / PS register rN = TEXCOORDN, unless the caller
//                passes the pixel shader's own interpolator table (raw VS + container PS pairs).
#include "raw_translate.h"

#include "shader_recompiler.h"

#include <cstring>
#include <regex>

namespace
{
    struct Writer
    {
        std::vector<uint8_t> data;
        size_t Size() const { return data.size(); }
        void U32(uint32_t v)
        {
            uint8_t b[4] = { uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v) };
            data.insert(data.end(), b, b + 4);
        }
        void U16(uint16_t v)
        {
            uint8_t b[2] = { uint8_t(v >> 8), uint8_t(v) };
            data.insert(data.end(), b, b + 2);
        }
        void Str(const std::string& s) { data.insert(data.end(), s.begin(), s.end()); data.push_back(0); }
        void Align(size_t a) { while (data.size() % a) data.push_back(0); }
        void Put32(size_t at, uint32_t v)
        {
            data[at] = uint8_t(v >> 24); data[at + 1] = uint8_t(v >> 16); data[at + 2] = uint8_t(v >> 8); data[at + 3] = uint8_t(v);
        }
    };

    struct ConstantDecl
    {
        std::string name;
        uint16_t registerSet;  // RegisterSet
        uint16_t registerIndex;
        uint16_t registerCount;
    };

    std::vector<uint8_t> BuildContainer(const uint32_t* code, uint32_t dwords, bool pixel,
                                        const std::vector<uint32_t>& vertexElements,
                                        const std::vector<uint32_t>& interpolators, uint32_t paramGenReg = 0xFF)
    {
        Writer w;
        // ShaderContainer (offsets patched below)
        w.U32(0x102A1100 | (pixel ? 0 : 1)); // flags (bit 0 set = vertex shader)
        w.U32(0);                            // virtualSize
        w.U32(dwords * 4);                   // physicalSize
        w.U32(0);                            // fieldC
        w.U32(0);                            // constantTableOffset
        w.U32(0);                            // definitionTableOffset
        w.U32(0);                            // shaderOffset
        w.U32(0);                            // field1C
        w.U32(0);                            // field20

        // Constant table container
        std::vector<ConstantDecl> constants;
        constants.push_back({ "g_C", 2 /* Float4 */, 0, uint16_t(256) });
        for (uint16_t i = 0; i < 16; i++)
            constants.push_back({ "g_S" + std::to_string(i), 3 /* Sampler */, i, 1 });
        for (uint16_t i = 0; i < 32; i++)
            constants.push_back({ "g_B" + std::to_string(i), 0 /* Bool */, i, 1 });

        w.Align(4);
        size_t ctc = w.Size();
        w.Put32(16, uint32_t(ctc));
        w.U32(0); // container size (patched)
        size_t ct = w.Size(); // constantTableData base: offsets below are relative to it
        w.U32(28);  // size
        w.U32(0);   // creator
        w.U32(0);   // version
        w.U32(uint32_t(constants.size()));
        w.U32(28);  // constantInfo offset (right after this header)
        w.U32(0);   // flags
        w.U32(0);   // target
        size_t infos = w.Size();
        for (size_t i = 0; i < constants.size(); i++)
            for (int j = 0; j < 5; j++)
                w.U32(0); // ConstantInfo is 20 bytes
        // One shared TypeInfo (float4 vector)
        size_t typeInfo = w.Size() - ct;
        w.U16(1); w.U16(3); w.U16(1); w.U16(4); w.U16(1); w.U16(0); w.U32(0);
        for (size_t i = 0; i < constants.size(); i++)
        {
            size_t name = w.Size() - ct;
            w.Str(constants[i].name);
            size_t at = infos + i * 20;
            w.Put32(at, uint32_t(name));
            w.data[at + 4] = uint8_t(constants[i].registerSet >> 8); w.data[at + 5] = uint8_t(constants[i].registerSet);
            w.data[at + 6] = uint8_t(constants[i].registerIndex >> 8); w.data[at + 7] = uint8_t(constants[i].registerIndex);
            w.data[at + 8] = uint8_t(constants[i].registerCount >> 8); w.data[at + 9] = uint8_t(constants[i].registerCount);
            w.Put32(at + 12, uint32_t(typeInfo));
        }
        w.Align(4);
        w.Put32(ctc, uint32_t(w.Size() - ctc));

        // Definition table: no float4 / int4 definitions.
        size_t defs = w.Size();
        w.Put32(20, uint32_t(defs));
        for (int i = 0; i < 5; i++)
            w.U32(0);
        w.U32(0); // end of float4 definitions
        w.U32(0); // end of int4 definitions
        w.U32(0);

        // Shader header
        size_t shader = w.Size();
        w.Put32(24, uint32_t(shader));
        w.U32(0);                                  // physicalOffset
        w.U32(dwords * 4);                         // size in bytes
        w.U32(0);                                  // field8
        w.U32(pixel ? ((paramGenReg & 0xFF) << 8) : 0); // fieldC: pixel position register (0xFF = none)
        w.U32(0);                                  // field10
        w.U32(uint32_t(interpolators.size()) << 5); // interpolatorInfo
        if (pixel)
        {
            w.U32(0);   // field18
            w.U32(0x1); // outputs: color 0
            for (uint32_t v : interpolators)
                w.U32(v);
        }
        else
        {
            w.U32(0); // field18
            w.U32(uint32_t(vertexElements.size()));
            w.U32(0); // field20
            for (uint32_t v : vertexElements)
                w.U32(v);
            for (uint32_t v : interpolators)
                w.U32(v);
        }
        w.Align(16);
        w.Put32(4, uint32_t(w.Size())); // virtualSize
        for (uint32_t i = 0; i < dwords; i++)
            w.U32(code[i]);
        return std::move(w.data);
    }

    // Interpolator / vertex element encodings (shader.h bitfields, little-endian bit order).
    uint32_t InterpolatorValue(uint32_t usage, uint32_t usageIndex, uint32_t reg)
    {
        return (usageIndex & 0xF) | ((usage & 0xF) << 4) | ((reg & 0xF) << 8);
    }
    uint32_t VertexElementValue(uint32_t address, uint32_t usage, uint32_t usageIndex)
    {
        return (address & 0xFFF) | ((usage & 0xF) << 12) | ((usageIndex & 0xF) << 16);
    }
    constexpr uint32_t kUsageTexCoord = 5;

    std::string Recompile(const std::vector<uint8_t>& container, const std::string& include)
    {
        ShaderRecompiler recompiler;
        recompiler.recompile(container.data(), include);
        return std::move(recompiler.out);
    }
}

namespace xenosraw
{
    bool Translate(const uint32_t* code, uint32_t dwords, bool pixel, const std::string& include,
                   const std::vector<Interpolator>* pixelInterpolators, Result& out, uint32_t paramGenReg)
    {
        out = {};
        try
        {
            std::vector<uint32_t> interpolators;
            if (pixel && pixelInterpolators)
            {
                // Raw pixel shader paired with a container vertex shader: register r receives what
                // the vertex shader exports to o<r>, under that export's semantic.
                std::vector<bool> used(16, false);
                for (const Interpolator& i : *pixelInterpolators)
                    if (i.reg < 16 && i.reg != paramGenReg)
                    {
                        interpolators.push_back(InterpolatorValue(i.usage, i.usageIndex, i.reg));
                        used[i.reg] = true;
                    }
                for (uint32_t r = 0; r < 16; r++)
                    if (!used[r] && r != paramGenReg)
                        interpolators.push_back(InterpolatorValue(kUsageTexCoord, r, r));
            }
            else if (pixel)
            {
                // The param-gen register (SQ_CONTEXT_MISC.param_gen_pos) receives the pixel
                // position instead of an interpolator.
                for (uint32_t r = 0; r < 16; r++)
                    if (r != paramGenReg)
                        interpolators.push_back(InterpolatorValue(kUsageTexCoord, r, r));
            }
            else if (pixelInterpolators)
            {
                // VS export oK feeds PS register K: use the pixel shader's usage for register K.
                for (uint32_t k = 0; k < 16; k++)
                {
                    uint32_t usage = kUsageTexCoord, index = k;
                    for (const Interpolator& i : *pixelInterpolators)
                        if (i.reg == k)
                        {
                            usage = i.usage;
                            index = i.usageIndex;
                        }
                    interpolators.push_back(InterpolatorValue(usage, index, k));
                }
            }
            else
            {
                for (uint32_t r = 0; r < 16; r++)
                    interpolators.push_back(InterpolatorValue(kUsageTexCoord, r, r));
            }

            std::vector<uint32_t> elements;
            if (!pixel)
            {
                // Pass 1: find the vertex fetch addresses (reported as undeclared).
                std::string first = Recompile(BuildContainer(code, dwords, false, {}, interpolators), include);
                static const std::regex fetch(R"(vfetch @(\d+) (?:not declared|setup))");
                for (auto it = std::sregex_iterator(first.begin(), first.end(), fetch); it != std::sregex_iterator(); ++it)
                {
                    uint32_t address = uint32_t(std::stoul((*it)[1].str()));
                    if (std::find(out.vertexFetchAddresses.begin(), out.vertexFetchAddresses.end(), address) == out.vertexFetchAddresses.end())
                        out.vertexFetchAddresses.push_back(address);
                }
                for (size_t i = 0; i < out.vertexFetchAddresses.size(); i++)
                    elements.push_back(VertexElementValue(out.vertexFetchAddresses[i], kUsageTexCoord, uint32_t(i)));
            }
            out.hlsl = Recompile(BuildContainer(code, dwords, pixel, elements, interpolators, pixel ? paramGenReg : 0xFF), include);
            if (!pixel)
                out.hlsl.insert(0, "#define XENOS_VERTEX_SHADER 1\n");
            return true;
        }
        catch (...)
        {
            return false;
        }
    }
}
