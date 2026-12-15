// Presenter post-processing (D3D12, pixel shaders on a fullscreen triangle): scales the game's 1280x720
// frame to the window / monitor size with bilinear filtering or AMD FidelityFX FSR 1 (EASU upscale +
// RCAS sharpening); a frame larger than the output (internal resolution) is averaged down instead (supersampling).
// Shaders: runtime/gpu/shaders/postfx.hlsl, embedded and compiled at startup.
#pragma once
#include <cstdint>

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct D3D12_CPU_DESCRIPTOR_HANDLE;

namespace rt::gpu::postfx
{
    enum class Scaler { Bilinear = 0, Fsr1 = 1 };

    // False: no pipelines (DXC missing / compile error); the presenter then copies 1:1.
    bool Init(ID3D12Device* device);
    bool Ready();
    bool FsrAvailable(); // FSR 1 pipelines compiled (else Scale falls back to bilinear)

    // Draws `src` (PIXEL_SHADER_RESOURCE, R8G8B8A8, srcW x srcH used) into the render target `rtv`
    // (RENDER_TARGET state) inside the rectangle x, y, w, h. `sharpness` 0..100 (FSR 1 only).
    void Scale(ID3D12GraphicsCommandList* list, ID3D12Resource* src, uint32_t srcW, uint32_t srcH, const D3D12_CPU_DESCRIPTOR_HANDLE& rtv,
               int x, int y, int w, int h, Scaler scaler, int sharpness);
}
