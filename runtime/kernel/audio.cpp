// Audio kernel imports. The title's XAudio2 engine registers a render driver client whose
// callback must fire once per hardware frame (256 samples @ 48 kHz); the engine then submits
// the mixed frame with XAudioSubmitRenderDriverFrame. Frames are discarded for now
// (host output comes in milestone 4).
#include "objects.h"
#include "thread.h"
#include "../memory.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

using namespace rt;

namespace rt { uint64_t XmaPacketsDecoded(); int64_t HostAudioQueuedFrames(); }

namespace
{
    std::atomic<uint32_t> s_callback{ 0 }, s_callbackArg{ 0 };
    std::atomic<bool> s_running{ false };
    std::atomic<uint64_t> s_framesSubmitted{ 0 };
    std::atomic<uint64_t> s_xmaDrained{ 0 };
    std::atomic<uint64_t> s_xmaKicks{ 0 };
    std::mutex s_xmaMutex;
    std::vector<uint32_t> s_xmaContexts;
}

// XAudioRegisterRenderDriverClient(callback_info*, driver*)
GUEST_IMPORT(XAudioRegisterRenderDriverClient)
{
    uint32_t info = ctx.r3.u32;
    s_callback = r32(info);
    // The callback receives a pointer to a slot holding the client argument (it starts with
    // `lwz r3,0(r3)`), as the kernel's audio driver does.
    uint32_t slot = AllocSystem(4);
    w32(slot, r32(info + 4));
    s_callbackArg = slot;
    w32(ctx.r4.u32, 0x41550000);
    LOGI("XAudioRegisterRenderDriverClient(callback=%08X, arg=%08X)", s_callback.load(), s_callbackArg.load());

    bool expected = false;
    if (s_running.compare_exchange_strong(expected, true))
    {
        RunHostGuestThread("XAudio render", []
        {
            using clock = std::chrono::steady_clock;
            auto next = clock::now();
            auto lastLog = next;
            const auto period = std::chrono::nanoseconds(1'000'000'000ull * 256 / 48000);
            while (s_running)
            {
                if (g_traceImports && clock::now() - lastLog > std::chrono::seconds(2))
                {
                    lastLog = clock::now();
                    size_t nctx;
                    { std::lock_guard lock(s_xmaMutex); nctx = s_xmaContexts.size(); }
                    LOGT("XAudio: frames submitted=%llu, xma contexts=%zu, xma packets decoded=%llu, kicks=%llu",
                         s_framesSubmitted.load(), nctx, XmaPacketsDecoded(), s_xmaKicks.load());
                    {
                        std::string regs;
                        char rb[32];
                        for (uint32_t a = 0x7FEA0000; a < 0x7FEA4000; a += 4)
                            if (uint32_t v = r32(a)) { snprintf(rb, sizeof(rb), " [%03X]=%08X", (a - 0x7FEA0000) / 4, v); regs += rb; }
                        LOGT("XMA MMIO:%s", regs.c_str());
                    }
                    std::lock_guard lock(s_xmaMutex);
                    for (uint32_t c : s_xmaContexts)
                    {
                        std::string s;
                        char b[16];
                        for (int i = 0; i < 16; i++) { snprintf(b, sizeof(b), " %08X", r32(c + i * 4)); s += b; }
                        LOGT("XMA ctx %08X:%s", c, s.c_str());
                    }
                }
                // Pace the mixer on the sound card: keep ~50 ms queued on the host. Fall back to
                // the nominal hardware period when there is no output device.
                int64_t queued = HostAudioQueuedFrames();
                if (queued >= 0)
                {
                    if (queued >= 48000 / 20)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        continue;
                    }
                }
                else
                {
                    next += period;
                    std::this_thread::sleep_until(next);
                }
                if (uint32_t cb = s_callback.load())
                    CallGuest(cb, { s_callbackArg.load() });
            }
        });
    }
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(XAudioUnregisterRenderDriverClient)
{
    s_callback = 0;
    ctx.r3.u64 = STATUS_SUCCESS;
}

// XAudioSubmitRenderDriverFrame(driver, samples*) - 6 channels x 256 big-endian floats
namespace rt { void HostAudioSubmitFrame(uint32_t samples); }

GUEST_IMPORT(XAudioSubmitRenderDriverFrame)
{
    s_framesSubmitted++;
    HostAudioSubmitFrame(ctx.r4.u32);
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(XAudioGetSpeakerConfig)
{
    w32(ctx.r3.u32, 0x00010001);
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(XAudioGetVoiceCategoryVolume)
{
    float one = 1.0f;
    uint32_t bits;
    memcpy(&bits, &one, 4);
    w32(ctx.r4.u32, bits);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------
// XMA hardware decoder (kernel/xma.cpp) and its MMIO registers (0x7FEA0000 + reg*4):
//   0x600 ContextArrayAddress: physical address of the 320-entry context array (64 bytes each)
//   0x650..0x659 Kick, 0x690..0x699 Lock, 0x6A0..0x6A9 Clear: 32 contexts per register, bit i of
//   register g selects context g*32+i. The title's XAudio2 updates a context in memory, then
//   kicks it; the hardware decodes once per kick. MMIO is plain memory here, so a host thread
//   polls (and atomically clears) these registers.
// ---------------------------------------------------------------------------
namespace rt
{
    void XmaProcessContext(uint32_t context);
    void XmaReleaseContext(uint32_t context);
    void XmaClearContext(uint32_t context);
    uint64_t XmaPacketsDecoded();
}

namespace
{
    constexpr uint32_t kXmaMmio = 0x7FEA0000;
    constexpr uint32_t kXmaContextCount = 320;
    std::atomic<bool> s_xmaThread{ false };
    uint32_t s_xmaArrayPhys = 0;
    bool s_xmaUsed[kXmaContextCount] = {};

    uint32_t XmaContextAddress(uint32_t index) { return 0xA0000000u + s_xmaArrayPhys + index * 64; }

    // Kick/lock/clear bits written by the title, accumulated per register. The registers are
    // write-1-to-set on the hardware; as plain memory a second write before the poll overwrote
    // the first one and that context's kick was lost (its stream then stalled forever: music and
    // voices). The title's register writers are hooked below and OR their value in here.
    std::atomic<uint32_t> s_xmaPending[0x6B0 - 0x650] = {};

    uint32_t XmaTakeRegister(uint32_t reg)
    {
        std::atomic_ref<uint32_t> r(*g2h<uint32_t>(kXmaMmio + reg * 4));
        uint32_t v = r.exchange(0); // XMA registers are little-endian (accessed with lwbrx/stwbrx)
        return v | s_xmaPending[reg - 0x650].exchange(0);
    }

    void XmaPollRegisters()
    {
        for (uint32_t g = 0; g < 10; g++)
        {
            if (uint32_t clear = XmaTakeRegister(0x6A0 + g))
                for (uint32_t i = 0; i < 32; i++)
                    if (clear & (1u << i))
                        XmaClearContext(XmaContextAddress(g * 32 + i));
            XmaTakeRegister(0x690 + g); // lock: contexts only run when kicked anyway
            if (uint32_t kick = XmaTakeRegister(0x650 + g))
                for (uint32_t i = 0; i < 32; i++)
                    if (kick & (1u << i))
                        XmaProcessContext(XmaContextAddress(g * 32 + i));
        }
    }

    void StartXmaThread()
    {
        bool expected = false;
        if (!s_xmaThread.compare_exchange_strong(expected, true))
            return;
        std::thread([]
        {
            SetHostThreadName("XMA decoder");
            for (;;)
            {
                {
                    std::lock_guard lock(s_xmaMutex);
                    XmaPollRegisters();
                }
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
        }).detach();
    }
}

// XMACreateContext(context*) - allocates a context from the hardware context array
GUEST_IMPORT(XMACreateContext)
{
    std::lock_guard lock(s_xmaMutex);
    if (!s_xmaArrayPhys)
    {
        s_xmaArrayPhys = g_physicalHeap.Alloc(kXmaContextCount * 64, 0x1000);
        *g2h<uint32_t>(kXmaMmio + 0x600 * 4) = s_xmaArrayPhys; // little-endian register
        LOGI("XMA context array at physical %08X", s_xmaArrayPhys);
    }
    uint32_t index = 0;
    while (index < kXmaContextCount && s_xmaUsed[index])
        index++;
    if (index == kXmaContextCount)
    {
        w32(ctx.r3.u32, 0);
        ctx.r3.u64 = STATUS_NO_MEMORY;
        return;
    }
    s_xmaUsed[index] = true;
    uint32_t addr = XmaContextAddress(index);
    memset(g2h<void>(addr), 0, 64);
    s_xmaContexts.push_back(addr);
    w32(ctx.r3.u32, addr);
    StartXmaThread();
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(XMAReleaseContext)
{
    std::lock_guard lock(s_xmaMutex);
    uint32_t addr = ctx.r3.u32;
    std::erase(s_xmaContexts, addr);
    XmaReleaseContext(addr);
    if (s_xmaArrayPhys)
    {
        uint32_t index = (PhysicalOffset(addr) - s_xmaArrayPhys) / 64;
        if (index < kXmaContextCount)
            s_xmaUsed[index] = false;
    }
    ctx.r3.u64 = STATUS_SUCCESS;
}

// Mid-asm hook (config/bakugan.toml) placed before every `stwbrx value,0,address` of the title's
// XMA HAL that targets the kick/lock/clear registers (address = 0x7FEA0000 + reg*4; the value is
// stored byte-reversed, i.e. little-endian, which is how XmaTakeRegister reads it).
void XmaRegisterStoreHook(PPCRegister& value, PPCRegister& address)
{
    uint32_t addr = address.u32;
    if (addr >= kXmaMmio + 0x650 * 4 && addr < kXmaMmio + 0x6B0 * 4)
    {
        uint32_t reg = (addr - kXmaMmio) / 4;
        if (reg >= 0x690 && reg < 0x6A0)
        {
            // Lock: the title is about to modify these contexts and expects the decoder to leave
            // them alone. Wait for a decode pass in progress (it holds s_xmaMutex) and drop kicks
            // queued before the lock; the title kicks again after its update.
            std::lock_guard lock(s_xmaMutex);
            uint32_t g = reg - 0x690;
            s_xmaPending[g].fetch_and(~value.u32);
            std::atomic_ref<uint32_t>(*g2h<uint32_t>(kXmaMmio + (0x650 + g) * 4)).fetch_and(~value.u32);
            return;
        }
        s_xmaPending[reg - 0x650].fetch_or(value.u32);
        if (reg < 0x660)
            s_xmaKicks++;
    }
}
