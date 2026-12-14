#pragma once
// Native D3D12 renderer driven by the command processor's register state (runtime/gpu).
#include <cstdint>
#include <vector>

namespace rt::gpu::render
{
    struct ShaderSource
    {
        bool valid = false;
        bool container = false;         // translated offline (shaders_pc/hlsl/<containerHash>)
        uint64_t containerHash = 0;
        uint32_t containerAddress = 0;  // guest address of the D3D shader container
        std::vector<uint32_t> code;     // microcode as loaded by the GPU (host-order dwords)
        uint64_t codeHash = 0;
    };

    // VGT_DRAW_INITIATOR and, for DMA indices, VGT_DMA_BASE / VGT_DMA_SIZE.
    void Draw(const uint32_t* regs, uint32_t initiator, uint32_t indexBase, uint32_t indexSize,
              const ShaderSource& vs, const ShaderSource& ps);
    // EDRAM copy (RB_MODECONTROL == kCopy) and/or clear.
    void Resolve(const uint32_t* regs);
    // Ends the frame and shows the front buffer. Returns false if nothing could be shown from GPU
    // data (the caller then falls back to the memory front buffer).
    bool Swap(uint32_t frontBuffer, uint32_t width, uint32_t height);
}
