#pragma once
// Interface between the runtime (kernel HLE) and the Xenia GPU module. Only plain types here so
// runtime files don't need Xenia's headers.
#include <cstdint>

#ifdef BAKUGAN_WITH_XENIA
namespace xe { class Memory; }
#else
#include "../memory.h"
#endif

namespace rt
{
#ifdef BAKUGAN_WITH_XENIA
    xe::Memory* XeMemory();

    namespace xegpu
    {
        // Creates the UI thread + window and the D3D12 graphics system. Call after MemoryInit.
        bool Init(const char* title, uint32_t width, uint32_t height);
        bool Ready();

        void InitializeRingBuffer(uint32_t ptr, uint32_t sizeLog2);
        void EnableReadPointerWriteBack(uint32_t ptr, uint32_t blockSizeLog2);
        void SetInterruptCallback(uint32_t callback, uint32_t userData);
        void UpdateWritePointer(uint32_t value);
        void MarkVblank();                 // vblank counter + vblank interrupt
        uint32_t PhysicalAddress(uint32_t virtualAddress); // UINT32_MAX if not physical
    }
#else
    // Built without the Xenia GPU module (default): the native renderer is always used, so these
    // are never reached; PhysicalAddress maps the physical views directly.
    namespace xegpu
    {
        inline bool Init(const char*, uint32_t, uint32_t) { return false; }
        inline bool Ready() { return false; }
        inline void InitializeRingBuffer(uint32_t, uint32_t) {}
        inline void EnableReadPointerWriteBack(uint32_t, uint32_t) {}
        inline void SetInterruptCallback(uint32_t, uint32_t) {}
        inline void UpdateWritePointer(uint32_t) {}
        inline void MarkVblank() {}
        inline uint32_t PhysicalAddress(uint32_t a) { return IsPhysicalAddress(a) ? PhysicalOffset(a) : UINT32_MAX; }
    }
#endif

    // Implemented by the runtime (kernel/video.cpp): runs the title's graphics interrupt
    // callback on the calling host-guest thread as hardware thread `cpu`.
    void GpuDispatchInterrupt(uint32_t callback, uint32_t userData, uint32_t source, uint32_t cpu);
    // Called before each interrupt so CPU reads of GPU registers see the GPU's values.
    void GpuMirrorRegisters(const uint32_t* registers, uint32_t count);
}
