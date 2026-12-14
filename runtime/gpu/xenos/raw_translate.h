#pragma once
// Plain interface to the raw-microcode translator (implemented inside XenosRecompCore).
#include <cstdint>
#include <string>
#include <vector>

namespace xenosraw
{
    struct Interpolator
    {
        uint32_t usage;      // DeclUsage
        uint32_t usageIndex;
        uint32_t reg;        // pixel shader register
    };

    struct Result
    {
        std::string hlsl;
        // Vertex shaders: instruction address of each vertex fetch, in input order (input i has
        // semantic TEXCOORDi).
        std::vector<uint32_t> vertexFetchAddresses;
    };

    // `code`: microcode dwords in host order (as read from the ring buffer). `include`: the text of
    // shader_common.h. `pixelInterpolators`: the interpolator table of the other stage when it is a
    // container shader - for a vertex shader, the pixel shader's (usage per PS register); for a
    // pixel shader, the vertex shader's exports with reg = export register. nullptr = link by
    // register as TEXCOORDn.
    // `paramGenReg`: pixel shaders - register that receives the pixel position (SQ_PROGRAM_CNTL.
    // param_gen with SQ_CONTEXT_MISC.param_gen_pos), 0xFF = none.
    bool Translate(const uint32_t* code, uint32_t dwords, bool pixel, const std::string& include,
                   const std::vector<Interpolator>* pixelInterpolators, Result& out, uint32_t paramGenReg = 0xFF);
}
