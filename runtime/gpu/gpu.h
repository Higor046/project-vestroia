#pragma once
// Native GPU backend (default; BAKUGAN_RENDERER=xenia selects the Xenia GPU module instead): our own Xenos command processor + D3D12 renderer,
// replacing Xenia's GPU module. Same entry points as rt::xegpu (runtime/xenia_glue/xe_glue.h);
// kernel/video.cpp and app/main.cpp pick the backend with rt::gpu::UseNative().
#include <cstdint>

namespace rt::gpu
{
    bool UseNative();

    bool Init(const char* title, uint32_t width, uint32_t height);
    void InitializeRingBuffer(uint32_t ptr, uint32_t sizeLog2);
    void EnableReadPointerWriteBack(uint32_t ptr, uint32_t blockSizeLog2);
    void SetInterruptCallback(uint32_t callback, uint32_t userData);
    void UpdateWritePointer(uint32_t value);
    void MarkVblank();

    // ---- internal (command processor <-> presenter) ----
    namespace detail
    {
        // Host pointer for a GPU (physical) address: low 29 bits, the raw physical view.
        uint8_t* Physical(uint32_t address);
        // Present a frame. `frontBuffer` is the physical address of the front buffer texture
        // (tiled 8_8_8_8), 0 = nothing resolved yet.
        void Present(uint32_t frontBuffer, uint32_t width, uint32_t height);
        bool PresenterInit(const char* title, uint32_t width, uint32_t height);
        // Time (QPC ticks) the command processor thread spent idle, waiting for the game: the room left
        // for the 60 fps in-between frames.
        uint64_t CommandProcessorIdleTicks();
        // The last emulated vblank: QueryPerformanceCounter time and count (60 fps pacing).
        void CommandProcessorLastVblank(int64_t& qpc, uint32_t& count);
    }
}

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Resource;
struct ID3D12GraphicsCommandList;

namespace rt::gpu
{
    namespace detail
    {
        ID3D12Device* PresenterDevice();
        ID3D12CommandQueue* PresenterQueue();
        // GPU timestamp into the presenter's query heap (slot 0 = start of the renderer's frame).
        void GpuTimestamp(ID3D12GraphicsCommandList* list, uint32_t slot);
        // Live video options (pause menu): 0 bilinear / 1 FSR 1, sharpness 0..100.
        void PresenterSetScaler(int scaler, int sharpness);
        // Anisotropic filtering of the game's linear samplers: 1 (off), 2, 4, 8, 16.
        void RendererSetAnisotropy(int level);
        // Post-process anti-aliasing of the 3D scene (before the HUD): 0 off, 1 FXAA, 2 SMAA.
        void RendererSetAntiAliasing(int mode);
        // Internal resolution in percent (100, 150, 200, 300, 400): EDRAM surfaces rendered that much larger.
        void RendererSetRenderScale(int percent);
        // Frame rate by interpolation (renderer.cpp InterpolatedFrame / presenter pacing thread): 30 (the game's
        // own, off), 60 (one in-between picture per game frame) or 120 (three; with VSync no more than the display
        // shows).
        void RendererSetFpsTarget(int fps);
        bool PresenterVsync();
        void PresenterSetFpsCounter(bool on);
        ID3D12Resource* PresenterQueueTarget(uint32_t slot, uint32_t width, uint32_t height);
        void PresenterQueueFrames(uint32_t count, const int64_t* due, const char* kinds);
        // The display's last vblank (QueryPerformanceCounter time) and refresh period in ticks; false while unknown.
        bool PresenterDisplayVblank(int64_t& qpc, double& periodTicks);
        // Shows a GPU texture (R8G8B8A8, COPY_SOURCE state on entry/exit) instead of untiling memory.
        // wait = false: returns without waiting for the GPU (the next present waits).
        void PresentTexture(ID3D12Resource* texture, uint32_t width, uint32_t height, bool wait = true);
    }
}
