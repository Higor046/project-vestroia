// Video kernel imports (Vd*) wired to Xenia's GPU (runtime/xenia_glue).
//
// The title's statically linked D3D writes PM4 packets into a ring buffer and bumps the
// CP_RB_WPTR register through MMIO (0x7FC80000 + reg*4). The register window is plain memory
// here: a poll thread forwards WPTR changes to Xenia's command processor, which executes the
// packets (drawing with D3D12), writes fences/read pointer back and raises interrupts, which
// are run on the calling host-guest thread by GpuDispatchInterrupt.
#include "objects.h"
#include "thread.h"
#include "../memory.h"
#include "../xenia_glue/xe_glue.h"
#include "../gpu/gpu.h"
#include "../gpu/pause_menu.h"
#ifdef BAKUGAN_D3D_TRACE
#include "../hooks/d3d_trace.h"
#endif

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

using namespace rt;

namespace rt
{
    constexpr uint32_t kGpuMmioBase = 0x7FC80000;
    constexpr uint32_t REG_CP_RB_WPTR = 0x01C5;
    constexpr uint32_t REG_D1MODE_VBLANK_VLINE_STATUS = 0x1951;
    constexpr uint32_t REG_SHADER_CONSTANT_FETCH_00_0 = 0x4800;

    static std::atomic<uint32_t> s_interruptData{ 0 };
    static std::atomic<bool> s_gpuStarted{ false };
    // Bumped when the ring buffer is (re)initialized: the write pointer poller then forwards the
    // next value even if it equals the one it last saw.
    static std::atomic<uint32_t> s_ringGeneration{ 0 };

    // ---- called by the Xenia glue ----

    // Runs the title's graphics interrupt handler as if on hardware thread `cpu`: the handler
    // reads the current processor number from the KPCR (r13+0x10C) to acknowledge the
    // interrupt in D3D's pending-CPU mask.
    void GpuDispatchInterrupt(uint32_t callback, uint32_t userData, uint32_t source, uint32_t cpu)
    {
        PPCContext* ctx = CurrentContext();
        if (!ctx)
            return; // not a guest-capable thread
        uint32_t kpcr = ctx->r13.u32;
        uint8_t savedCpu = r8(kpcr + kKpcrCurrentCpu);
        w8(kpcr + kKpcrCurrentCpu, uint8_t(cpu));
        CallGuest(callback, { source, userData });
        w8(kpcr + kKpcrCurrentCpu, savedCpu);
    }

    // Copies registers the GPU changed since the last call into the MMIO window (D3D's
    // interrupt handler reads e.g. the scratch registers). Registers only the CPU writes keep
    // the CPU's values.
    void GpuMirrorRegisters(const uint32_t* registers, uint32_t count)
    {
        static std::vector<uint32_t> shadow;
        static std::atomic_flag busy;
        while (busy.test_and_set(std::memory_order_acquire)) {}
        if (shadow.size() != count)
            shadow.assign(count, 0);
        uint32_t limit = std::min<uint32_t>(count, 0x4000); // MMIO window is 64 KB
        for (uint32_t i = 0; i < limit; i++)
        {
            uint32_t v = registers[i];
            if (v != shadow[i] && i != REG_CP_RB_WPTR)
            {
                shadow[i] = v;
                w32(kGpuMmioBase + i * 4, v);
            }
        }
        busy.clear(std::memory_order_release);
    }

    static void WritePointerPollLoop()
    {
        uint32_t last = 0, generation = 0;
        for (;;)
        {
            uint32_t wptr = r32(kGpuMmioBase + REG_CP_RB_WPTR * 4);
            uint32_t currentGeneration = s_ringGeneration.load();
            if (currentGeneration != generation)
            {
                generation = currentGeneration;
                last = 0; // the command processor's write pointer was reset to 0
            }
            if (wptr != last)
            {
                last = wptr;
                if (gpu::UseNative()) gpu::UpdateWritePointer(wptr); else xegpu::UpdateWritePointer(wptr);
            }
            else
            {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }
    }

    static void VblankLoop()
    {
        using clock = std::chrono::steady_clock;
        auto next = clock::now();
        for (;;)
        {
            next += std::chrono::microseconds(16667);
            std::this_thread::sleep_until(next);
            if (gpu::menu::IsOpen())
                continue; // Project Vestroia menu: the game is paused, no vblank
            // D1MODE_VBLANK_VLINE_STATUS: the title's vblank handler only processes deferred work
            // (D3D callbacks, swaps) when bit 0 is set.
            w32(kGpuMmioBase + REG_D1MODE_VBLANK_VLINE_STATUS * 4, 1);
            if (gpu::UseNative()) gpu::MarkVblank(); else xegpu::MarkVblank();
        }
    }

    static void StartGpu()
    {
        bool expected = false;
        if (!s_gpuStarted.compare_exchange_strong(expected, true))
            return;
        RunHostGuestThread("GPU write pointer", WritePointerPollLoop);
        RunHostGuestThread("GPU vblank", VblankLoop);
    }

    // The interrupt callback's user data is the title's D3D device.
    uint32_t D3DDevicePointer() { return s_interruptData.load(); }

    // X_VIDEO_MODE
    static void WriteVideoMode(uint32_t m)
    {
        w32(m + 0x00, 1280);  // display width
        w32(m + 0x04, 720);   // display height
        w32(m + 0x08, 0);     // interlaced
        w32(m + 0x0C, 1);     // widescreen
        w32(m + 0x10, 1);     // hi-def
        float hz = 60.0f;
        uint32_t bits;
        memcpy(&bits, &hz, 4);
        w32(m + 0x14, bits);  // refresh rate
        w32(m + 0x18, 1);     // video standard (NTSC)
        w32(m + 0x1C, 0x4A);  // unknown
        w32(m + 0x20, 0x01);  // unknown
        w32(m + 0x24, 0);
        w32(m + 0x28, 0);
        w32(m + 0x2C, 0);
    }
}

GUEST_IMPORT(VdQueryVideoMode) { WriteVideoMode(ctx.r3.u32); }
GUEST_IMPORT(XGetVideoMode) { WriteVideoMode(ctx.r3.u32); }
GUEST_IMPORT(VdQueryVideoFlags) { ctx.r3.u64 = 0x3; /* widescreen | hi-def */ }

GUEST_IMPORT(VdGetCurrentDisplayInformation)
{
    uint32_t d = ctx.r3.u32;
    memset(g2h<void>(d), 0, 0x58);
    w16(d + 0x00, 1280);  // front buffer width
    w16(d + 0x02, 720);   // front buffer height
    w16(d + 0x10, 1280);  // display width
    w16(d + 0x12, 720);   // display height
    w16(d + 0x48, 1280);
    w16(d + 0x4A, 720);
}

GUEST_IMPORT(VdGetCurrentDisplayGamma)
{
    w32(ctx.r3.u32, 1);
    float g = 2.22222233f;
    uint32_t bits;
    memcpy(&bits, &g, 4);
    w32(ctx.r4.u32, bits);
}

GUEST_IMPORT(VdInitializeEngines) { ctx.r3.u64 = 1; }
GUEST_IMPORT(VdShutdownEngines) {}
GUEST_IMPORT(VdEnableDisableClockGating) { ctx.r3.u64 = 0; }
GUEST_IMPORT(VdRetrainEDRAM) { ctx.r3.u64 = 0; }
GUEST_IMPORT(VdRetrainEDRAMWorker) { ctx.r3.u64 = 0; }
GUEST_IMPORT(VdIsHSIOTrainingSucceeded) { ctx.r3.u64 = 1; }
GUEST_IMPORT(VdCallGraphicsNotificationRoutines) { ctx.r3.u64 = 0; }
GUEST_IMPORT(VdSetDisplayMode) { ctx.r3.u64 = 0; }
GUEST_IMPORT(VdPersistDisplay) { if (ctx.r4.u32) w32(ctx.r4.u32, 0); ctx.r3.u64 = 1; }
GUEST_IMPORT(VdInitializeScalerCommandBuffer) { ctx.r3.u64 = 0; }

GUEST_IMPORT(VdSetGraphicsInterruptCallback)
{
    s_interruptData = ctx.r4.u32;
    if (gpu::UseNative()) gpu::SetInterruptCallback(ctx.r3.u32, ctx.r4.u32); else xegpu::SetInterruptCallback(ctx.r3.u32, ctx.r4.u32);
    LOGI("VdSetGraphicsInterruptCallback(%08X, %08X)", ctx.r3.u32, ctx.r4.u32);
}

// VdInitializeRingBuffer(physical address, size_log2)
GUEST_IMPORT(VdInitializeRingBuffer)
{
    LOGI("VdInitializeRingBuffer(%08X, log2=%u)", ctx.r3.u32, ctx.r4.u32);
    w32(kGpuMmioBase + REG_CP_RB_WPTR * 4, 0);
    if (gpu::UseNative()) gpu::InitializeRingBuffer(ctx.r3.u32, ctx.r4.u32); else xegpu::InitializeRingBuffer(ctx.r3.u32, ctx.r4.u32);
    s_ringGeneration++;
    StartGpu();
}

// VdEnableRingBufferRPtrWriteBack(physical address, block_size_log2)
GUEST_IMPORT(VdEnableRingBufferRPtrWriteBack)
{
    LOGI("VdEnableRingBufferRPtrWriteBack(%08X, %u)", ctx.r3.u32, ctx.r4.u32);
    if (gpu::UseNative()) gpu::EnableReadPointerWriteBack(ctx.r3.u32, ctx.r4.u32); else xegpu::EnableReadPointerWriteBack(ctx.r3.u32, ctx.r4.u32);
}

GUEST_IMPORT(VdGetSystemCommandBuffer)
{
    memset(g2h<void>(ctx.r3.u32), 0, 0x94);
    w32(ctx.r3.u32, 0xBEEF0000);
    w32(ctx.r4.u32, 0xBEEF0001);
}

GUEST_IMPORT(VdQuerySystemCommandBuffer) { ctx.r3.u64 = 0; }
GUEST_IMPORT(VdSetSystemCommandBuffer) { ctx.r3.u64 = 0; }
GUEST_IMPORT(VdSetSystemCommandBufferGpuIdentifierAddress) {}

// VdSwap(buffer_ptr, fetch_ptr, unk2, unk3, unk4, frontbuffer_ptr, texture_format_ptr,
//        color_space_ptr, width_ptr, height_ptr)
// Fills the 64 dwords D3D reserved in the ring buffer with Xenia's swap sequence: the front
// buffer texture fetch constant (with a physical base address) followed by PM4_XE_SWAP.
namespace rt { void HostAudioVideoFrame(); }

GUEST_IMPORT(VdSwap)
{
    uint32_t buf = ctx.r3.u32, fetch = ctx.r4.u32;
    // Test aid: BAKUGAN_TEST_FRAME_DELAY_MS=<ms> holds every frame (simulates a low frame rate).
    static const int testDelay = [] { const char* v = getenv("BAKUGAN_TEST_FRAME_DELAY_MS"); return v ? atoi(v) : 0; }();
    if (testDelay > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(testDelay));
    HostAudioVideoFrame(); // audio follows the video frame rate (host_audio.cpp)
    // Diagnostics: BAKUGAN_INVALIDATE_ALL=1 makes the GPU drop every cached copy of guest memory
    // each frame (tests for missed invalidations).
    static const bool invalidateAll = getenv("BAKUGAN_INVALIDATE_ALL") != nullptr;
    if (invalidateAll)
        HostWriteDone(0xA0000000, 0x1FFF0000);
    // Arguments 9 and 10 are passed on the stack (r1 + 0x54 + 8 * (n - 8)).
    uint32_t widthPtr = r32(ctx.r1.u32 + 0x54);
    uint32_t heightPtr = r32(ctx.r1.u32 + 0x5C);

    uint32_t fetchWords[6];
    for (int i = 0; i < 6; i++)
        fetchWords[i] = r32(fetch + i * 4);

    // dword_1 bits 12..31: base address >> 12 (a CPU virtual address in the D3D texture header)
    uint32_t frontVirtual = fetchWords[1] & 0xFFFFF000;
    uint32_t frontPhysical = xegpu::PhysicalAddress(frontVirtual);
    if (frontPhysical == UINT32_MAX)
    {
        LOGE("VdSwap: invalid front buffer address %08X", frontVirtual);
        frontPhysical = frontVirtual & 0x1FFFFFFF;
    }
    fetchWords[1] = (fetchWords[1] & 0xFFF) | (frontPhysical & 0xFFFFF000);

    uint32_t width = widthPtr ? r32(widthPtr) : 1280;
    uint32_t height = heightPtr ? r32(heightPtr) : 720;

    uint32_t o = 0;
    auto put = [&](uint32_t v) { w32(buf + 4 * o++, v); };
    put((0u << 30) | ((6u - 1) << 16) | REG_SHADER_CONSTANT_FETCH_00_0); // type 0, 6 registers
    for (uint32_t w : fetchWords)
        put(w);
    put((3u << 30) | ((4u - 1) << 16) | (0x64u << 8)); // type 3 PM4_XE_SWAP, 4 dwords
    put('SWAP');
    put(frontPhysical);
    put(width);
    put(height);
    while (o < 64)
        put(2u << 30); // type 2 (nop)

#ifdef BAKUGAN_D3D_TRACE
    d3dtrace::NoteSwap();
#endif
    static uint64_t frames = 0;
    if ((++frames % 600) == 1)
        LOGI("VdSwap: frame %llu (%ux%u, front buffer %08X)", frames, width, height, frontPhysical);
    ctx.r3.u64 = 0;
}
