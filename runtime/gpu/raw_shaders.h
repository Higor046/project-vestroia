#pragma once
#include "xenos/raw_translate.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace rt::gpu
{
    struct RawShader
    {
        std::shared_ptr<const std::vector<uint8_t>> dxil;
        std::vector<uint32_t> vertexFetchAddresses; // vertex shaders: input i (TEXCOORDi) <- this fetch
        uint32_t samplerMask = 0;                   // texture fetch constants sampled
    };

    // Translates and compiles raw microcode (host-order dwords). `key` identifies the code (and,
    // for vertex shaders, the interpolator table used). nullptr on failure. Thread-safe, cached.
    std::shared_ptr<const RawShader> GetRawShader(const uint32_t* code, uint32_t dwords, bool pixel, uint64_t key,
                                                  const std::vector<xenosraw::Interpolator>* pixelInterpolators = nullptr,
                                                  uint32_t paramGenReg = 0xFF);
}
