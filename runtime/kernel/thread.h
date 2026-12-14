#pragma once
#include "../common.h"

#include <functional>
#include <memory>

namespace rt
{
    struct GuestThread;

    // Layout constants for guest kernel structures we allocate per thread.
    constexpr uint32_t kKpcrSize = 0x1000;
    constexpr uint32_t kKThreadSize = 0xB00;

    // KPCR offsets
    constexpr uint32_t kKpcrTlsPtr = 0x0;
    constexpr uint32_t kKpcrSelf = 0x30;
    constexpr uint32_t kKpcrStackBase = 0x70;
    constexpr uint32_t kKpcrStackLimit = 0x74;
    constexpr uint32_t kKpcrCurrentThread = 0x100;
    constexpr uint32_t kKpcrCurrentCpu = 0x10C;
    constexpr uint32_t kKpcrDpcActive = 0x150;

    GuestThread* CurrentThread();
    uint32_t CurrentKThread();       // guest address of current KTHREAD
    uint32_t CurrentThreadId();
    PPCContext* CurrentContext();

    // Creates the main thread structures for the calling host thread and runs `entry`.
    void RunMainThread(uint32_t entry, uint32_t stackSize);

    // Calls a guest function on the current thread, preserving the caller's context.
    // Returns r3.
    uint64_t CallGuest(uint32_t address, std::initializer_list<uint64_t> args = {});

    // Runs a guest function on a new host thread with a fresh context (used for system
    // callbacks such as vblank interrupts and XAudio render callbacks).
    // Returns thread handle.
    uint32_t CreateGuestThread(uint32_t startAddress, uint32_t startContext, uint32_t xapiStartup,
                               uint32_t stackSize, bool suspended, uint32_t* outThreadId, const char* name = nullptr);

    // ---- user APCs (I/O completion routines etc.) ----
    // Queued to a thread and delivered when it performs an alertable wait; the routine is called
    // as routine(a1, a2, a3).
    void QueueApc(GuestThread* thread, uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3);
    bool HasPendingApcs();          // current thread
    bool DeliverApcs();             // current thread; returns true if any ran
    constexpr uint32_t STATUS_USER_APC = 0x000000C0;

    // Cooperative suspension point for NtSuspendThread targets.
    void CheckSuspend();
    void SetWaitDiagnostics(const uint32_t* headers, uint32_t count);

    // Scheduling emulation: a thread woken by a signal from a lower-priority thread runs
    // until it blocks again before the signaler continues (as the console's scheduler would
    // preempt). Priorities come from KeSetBasePriorityThread.
    int ThreadPriority(GuestThread* t);
    uint64_t ThreadWaitEnters(GuestThread* t);
    void HandoffTo(GuestThread* woken, uint64_t waitEntersAtWake);

    // Starts a host thread that acts as a guest thread (own KPCR/stack/context), so it can call
    // into guest code with CallGuest. Used for DPCs, interrupts, GPU and audio callbacks.
    void RunHostGuestThread(const char* name, std::function<void()> body);

    void ThreadingInit(uint32_t tlsSlotCount, uint32_t tlsRawData, uint32_t tlsDataSize, uint32_t tlsRawSize);
    void SetHostThreadName(const char* name);
}
