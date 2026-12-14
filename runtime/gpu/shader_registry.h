#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace rt::gpu
{
    struct ShaderInfo
    {
        uint64_t hash;           // XXH3 of the container = name of the XenosRecomp translation
        bool pixel;
        uint32_t microcodeDwords;
        uint32_t container;      // guest address of the container passed to Create*Shader
    };

    // Metadata copied from the container at creation (the container may be freed afterwards).
    struct ContainerMeta
    {
        std::vector<uint32_t> vertexElements; // VertexElement values (vertex shaders)
        std::vector<uint32_t> interpolators;  // Interpolator values
        // Per vertex element: original vfetch dst register | dst swizzle << 8 | 1 << 31 (0 = unknown).
        // D3D rewrites (and reorders) the fetches when binding a declaration; the dst register identifies them.
        std::vector<uint32_t> vertexElementFetch;
    };
    const ContainerMeta* GetContainerMeta(uint64_t hash);

    // Looks up the shader whose microcode was copied to `physical` by D3D Create*Shader.
    bool LookupShader(uint32_t physical, ShaderInfo& out);
    // Identifies a vertex shader loaded inline (IM_LOAD_IMMEDIATE, D3D's patched copy).
    bool MatchImmediateVertexShader(const uint32_t* code, uint32_t dwords, uint64_t codeHash, ShaderInfo& out);
    size_t RegisteredShaderCount();
}
