#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rt::gpu
{
    // DXIL for a container shader translated offline by XenosRecomp (shaders_pc/hlsl/<hash>.<vs|ps>.hlsl),
    // with the specialization constants baked in. nullptr if missing or failed. Thread-safe, cached.
    std::shared_ptr<const std::vector<uint8_t>> CompileContainerShader(uint64_t containerHash, bool pixel, uint32_t specConstants);

    // Texture fetch constants (bit per slot 0..31) a translated shader samples, from its HLSL.
    uint32_t SamplerMaskFromHlsl(const std::string& hlsl);
    // Same for a container shader (reads shaders_pc/hlsl once, cached).
    uint32_t ContainerSamplerMask(uint64_t containerHash, bool pixel);

    // DXIL for standalone HLSL with an explicit profile (e.g. L"gs_6_0") and HLSL language version.
    std::shared_ptr<const std::vector<uint8_t>> CompileHlslProfile(const std::string& source, const wchar_t* profile,
                                                                   const wchar_t* hlslVersion = L"2021");

    // DXIL for generated HLSL (raw microcode translations).
    std::shared_ptr<const std::vector<uint8_t>> CompileHlsl(const std::string& source, bool pixel, uint32_t specConstants);
}
