#include "thread.h"
#include "objects.h"
#include "../memory.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <string>
#include <condition_variable>
#include <mutex>
#include <semaphore>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>

namespace rt
{
    struct ThreadExit { uint32_t code; };

    struct GuestThread : KernelObject
    {
        const char* TypeName() const override { return "thread"; }

        uint32_t id = 0;
        uint32_t kthread = 0;
        uint32_t kpcr = 0;
        uint32_t stackBase = 0;   // lowest address
        uint32_t stackSize = 0;
        uint32_t tlsBlock = 0;
        uint32_t startAddress = 0, startContext = 0, xapiStartup = 0;
        uint32_t exitCode = 0;
        std::atomic<int> suspendCount{ 0 };
        std::counting_semaphore<1 << 20> resume{ 0 };
        PPCContext* ctx = nullptr;
        std::thread host;
        HANDLE hostHandle = nullptr;   // duplicated native handle, for diagnostics
        std::string threadName;
        uint32_t tlsSlots[64] = {};

        // suspension: hard (host SuspendThread while in recompiled code) or cooperative
        std::mutex suspendMutex;
        std::condition_variable suspendCv;
        bool started = false;
        bool hardSuspended = false;

        // diagnostics: objects currently waited on
        std::atomic<uint32_t> waitObjects[4] = {};
        std::atomic<uint32_t> waitCount{ 0 };

        // scheduling emulation
        std::atomic<int> priority{ 0 };
        std::atomic<uint64_t> waitEnters{ 0 };

        struct Apc { uint32_t routine, a1, a2, a3; };
        std::mutex apcMutex;
        std::vector<Apc> apcs;
        std::atomic<bool> apcPending{ false };
    };

    static thread_local GuestThread* t_current = nullptr;
    static thread_local std::shared_ptr<KernelObject> t_currentObj;
    static std::atomic<uint32_t> s_nextThreadId{ 1 };

    static uint32_t s_tlsSlotCount = 0, s_tlsRawData = 0, s_tlsDataSize = 0, s_tlsRawSize = 0;
    static std::mutex s_tlsMutex;
    static uint64_t s_tlsUsed = 0;  // bitmap of KeTlsAlloc slots

    static std::mutex s_threadsMutex;
    static std::vector<std::shared_ptr<GuestThread>> s_threads;
    static int HostPriorityFor(int increment);

    GuestThread* CurrentThread() { return t_current; }
    uint32_t CurrentKThread() { return t_current ? t_current->kthread : 0; }
    uint32_t CurrentThreadId() { return t_current ? t_current->id : 0; }
    PPCContext* CurrentContext() { return t_current ? t_current->ctx : nullptr; }
    std::shared_ptr<KernelObject> CurrentThreadObject() { return t_currentObj; }

    void QueueApc(GuestThread* t, uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3)
    {
        if (!t)
            return;
        {
            std::lock_guard lock(t->apcMutex);
            t->apcs.push_back({ routine, a1, a2, a3 });
            t->apcPending = true;
        }
        DispatcherNotifyAll();
    }

    bool HasPendingApcs()
    {
        return t_current && t_current->apcPending.load();
    }

    bool DeliverApcs()
    {
        GuestThread* t = t_current;
        if (!t || !t->apcPending)
            return false;
        std::vector<GuestThread::Apc> list;
        {
            std::lock_guard lock(t->apcMutex);
            list.swap(t->apcs);
            t->apcPending = false;
        }
        for (auto& a : list)
            CallGuest(a.routine, { a.a1, a.a2, a.a3 });
        return !list.empty();
    }

    void SetHostThreadName(const char* name)
    {
        wchar_t w[128];
        MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 128);
        SetThreadDescription(GetCurrentThread(), w);
    }

    void ThreadingInit(uint32_t tlsSlotCount, uint32_t tlsRawData, uint32_t tlsDataSize, uint32_t tlsRawSize)
    {
        s_tlsSlotCount = tlsSlotCount;
        s_tlsRawData = tlsRawData;
        s_tlsDataSize = tlsDataSize;
        s_tlsRawSize = tlsRawSize;
        LOGI("TLS: slots=%u raw=0x%08X data=0x%X raw_size=0x%X", tlsSlotCount, tlsRawData, tlsDataSize, tlsRawSize);
    }

    // Allocates the guest-side structures of a thread.
    static void SetupGuestStructures(GuestThread& t, uint32_t stackSize)
    {
        t.id = s_nextThreadId++;
        t.stackSize = (stackSize ? stackSize : 0x10000) + 0x1000;
        t.stackSize = (t.stackSize + 0xFFF) & ~0xFFFu;
        t.stackBase = g_systemHeap.Alloc(t.stackSize, 0x1000, 0, true);
        t.kpcr = AllocSystem(kKpcrSize);
        t.kthread = AllocSystem(kKThreadSize);

        // Static TLS block (copied from the XEX TLS template)
        uint32_t tlsSize = std::max<uint32_t>(s_tlsDataSize, 0x10) + s_tlsSlotCount * 4;
        t.tlsBlock = AllocSystem(tlsSize);
        if (s_tlsRawData && s_tlsRawSize)
            memcpy(g2h<uint8_t>(t.tlsBlock), g2h<uint8_t>(s_tlsRawData), s_tlsRawSize);

        uint32_t stackTop = t.stackBase + t.stackSize;
        w32(t.kpcr + kKpcrTlsPtr, t.tlsBlock);
        w32(t.kpcr + kKpcrSelf, t.kpcr);
        w32(t.kpcr + kKpcrStackBase, stackTop);
        w32(t.kpcr + kKpcrStackLimit, t.stackBase);
        w32(t.kpcr + kKpcrCurrentThread, t.kthread);
        w8(t.kpcr + kKpcrCurrentCpu, uint8_t(t.id % 6));
        w32(t.kpcr + kKpcrDpcActive, 0);

        InitDispatcherHeader(t.kthread, kThread, 0);
        // A few KTHREAD fields known to be read by titles (offsets as used by Xenia)
        w32(t.kthread + 0x5C, stackTop);        // stack base
        w32(t.kthread + 0x60, t.stackBase);     // stack limit
        w32(t.kthread + 0x68, t.tlsBlock);      // tls address
        w32(t.kthread + 0x14C, t.id);           // thread id
        w32(t.kthread + 0x150, t.startAddress);

        t.header = t.kthread;
    }

    static void InitContext(GuestThread& t)
    {
        t.ctx = static_cast<PPCContext*>(_aligned_malloc(sizeof(PPCContext), 64));
        memset(t.ctx, 0, sizeof(PPCContext));
        t.ctx->r1.u64 = t.stackBase + t.stackSize - 0x100;
        t.ctx->r13.u64 = t.kpcr;
        t.ctx->fpscr.loadFromHost();
    }

    static void RegisterHostHandle(GuestThread& t)
    {
        ::DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t.hostHandle, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
    }

    static void ThreadMain(std::shared_ptr<GuestThread> self)
    {
        t_current = self.get();
        t_currentObj = self;
        RegisterHostHandle(*self);
        if (int p = self->priority.load())
            SetThreadPriority(self->hostHandle, HostPriorityFor(p));
        char name[64];
        snprintf(name, sizeof(name), "guest %u %s", self->id, self->threadName.c_str());
        SetHostThreadName(name);

        if (self->suspendCount.load() > 0)
            self->resume.acquire();
        {
            std::lock_guard lock(self->suspendMutex);
            self->started = true;
        }

        InitContext(*self);
        PPCContext& ctx = *self->ctx;
        uint32_t exitCode = 0;
        try
        {
            if (self->xapiStartup)
            {
                ctx.r3.u64 = self->startAddress;
                ctx.r4.u64 = self->startContext;
                (PPC_LOOKUP_FUNC(g_base, self->xapiStartup))(ctx, g_base);
            }
            else
            {
                ctx.r3.u64 = self->startContext;
                (PPC_LOOKUP_FUNC(g_base, self->startAddress))(ctx, g_base);
            }
            exitCode = ctx.r3.u32;
        }
        catch (const ThreadExit& e)
        {
            exitCode = e.code;
        }

        LOGI("Thread %u exited (code %u)", self->id, exitCode);
        self->exitCode = exitCode;
        SignalObject(self->kthread);
    }

    uint32_t CreateGuestThread(uint32_t startAddress, uint32_t startContext, uint32_t xapiStartup,
                               uint32_t stackSize, bool suspended, uint32_t* outThreadId, const char* name)
    {
        auto t = std::make_shared<GuestThread>();
        t->startAddress = startAddress;
        t->startContext = startContext;
        t->xapiStartup = xapiStartup;
        if (name)
            t->threadName = name;
        else
        {
            char buf[32];
            snprintf(buf, sizeof(buf), "%08X", startAddress);
            t->threadName = buf;
        }
        SetupGuestStructures(*t, stackSize);
        if (suspended)
            t->suspendCount = 1;
        if (outThreadId)
            *outThreadId = t->id;

        uint32_t handle = CreateHandle(t);
        {
            std::lock_guard lock(s_threadsMutex);
            s_threads.push_back(t);
        }
        LOGI("Thread %u created: start=%08X ctx=%08X xapi=%08X stack=0x%X%s", t->id, startAddress, startContext,
             xapiStartup, t->stackSize, suspended ? " (suspended)" : "");
        t->host = std::thread(ThreadMain, t);
        t->host.detach();
        return handle;
    }

    std::string SymbolizeHost(uint64_t address);

    // Diagnostics (BAKUGAN_SAMPLE_AT=<seconds>[,<duration>]): samples every guest thread's host
    // stack (suspend + unwind) every 20 ms for a while and logs the most frequent call chains.
    static void StartSampler()
    {
        const char* e = getenv("BAKUGAN_SAMPLE_AT");
        if (!e)
            return;
        double at = atof(e), duration = 3.0;
        if (const char* comma = strchr(e, ','))
            duration = atof(comma + 1);
        std::thread([at, duration] {
            std::this_thread::sleep_for(std::chrono::milliseconds(int64_t(at * 1000)));
            std::map<std::pair<uint32_t, std::string>, int> counts;
            auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(int64_t(duration * 1000));
            while (std::chrono::steady_clock::now() < end)
            {
                std::vector<std::shared_ptr<GuestThread>> threads;
                {
                    std::lock_guard lock(s_threadsMutex);
                    threads = s_threads;
                }
                for (auto& t : threads)
                {
                    if (!t->hostHandle || SuspendThread(t->hostHandle) == DWORD(-1))
                        continue;
                    CONTEXT c = {};
                    c.ContextFlags = CONTEXT_FULL;
                    uint64_t frames[24] = {};
                    int n = 0;
                    if (GetThreadContext(t->hostHandle, &c))
                    {
                        for (; n < 24 && c.Rip; n++)
                        {
                            frames[n] = c.Rip;
                            DWORD64 imageBase = 0;
                            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
                            if (!fn)
                                break;
                            void* handlerData = nullptr;
                            DWORD64 establisher = 0;
                            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, fn, &c, &handlerData, &establisher, nullptr);
                        }
                    }
                    ResumeThread(t->hostHandle);
                    std::string chain;
                    for (int i = 0; i < n; i++)
                    {
                        std::string sym = SymbolizeHost(frames[i]);
                        size_t plus = sym.find('+');
                        std::string f = plus == std::string::npos ? sym : sym.substr(0, plus);
                        if (i > 0 && f.rfind("sub_", 0) != 0 && f.rfind("__imp__", 0) != 0)
                            continue; // keep the leaf and guest frames only
                        chain += (chain.empty() ? "" : " < ") + f;
                    }
                    counts[{ t->id, chain }]++;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            std::vector<std::pair<int, std::pair<uint32_t, std::string>>> sorted;
            for (auto& [k, v] : counts)
                sorted.push_back({ v, k });
            std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.first > b.first; });
            for (size_t i = 0; i < sorted.size() && i < 40; i++)
                LOGI("SAMPLE %4d t%u %s", sorted[i].first, sorted[i].second.first, sorted[i].second.second.c_str());
        }).detach();
    }

    void RunMainThread(uint32_t entry, uint32_t stackSize)
    {
        StartSampler();
        auto t = std::make_shared<GuestThread>();
        t->startAddress = entry;
        t->threadName = "main";
        SetupGuestStructures(*t, stackSize);
        CreateHandle(t);
        {
            std::lock_guard lock(s_threadsMutex);
            s_threads.push_back(t);
        }
        t_current = t.get();
        t_currentObj = t;
        RegisterHostHandle(*t);
        SetHostThreadName("guest main");
        InitContext(*t);

        LOGI("Main thread %u: entry=%08X stack=%08X-%08X kpcr=%08X", t->id, entry, t->stackBase,
             t->stackBase + t->stackSize, t->kpcr);
        try
        {
            (PPC_LOOKUP_FUNC(g_base, entry))(*t->ctx, g_base);
        }
        catch (const ThreadExit& e)
        {
            t->exitCode = e.code;
        }
        LOGI("Main thread returned");
        SignalObject(t->kthread);
    }

    void RunHostGuestThread(const char* name, std::function<void()> body)
    {
        auto t = std::make_shared<GuestThread>();
        t->threadName = name;
        SetupGuestStructures(*t, 0x40000);
        CreateHandle(t);
        {
            std::lock_guard lock(s_threadsMutex);
            s_threads.push_back(t);
        }
        LOGI("Host-driven guest thread %u: %s", t->id, name);
        t->host = std::thread([t, body = std::move(body)]
        {
            t_current = t.get();
            t_currentObj = t;
            RegisterHostHandle(*t);
            char buf[64];
            snprintf(buf, sizeof(buf), "guest %u %s", t->id, t->threadName.c_str());
            SetHostThreadName(buf);
            InitContext(*t);
            try { body(); }
            catch (const ThreadExit&) {}
            SignalObject(t->kthread);
        });
        t->host.detach();
    }

    // Diagnostics: suspend every guest thread and log its host call stack.
    void DumpAllThreads(std::string (*symbolize)(uint64_t))
    {
        std::vector<std::shared_ptr<GuestThread>> threads;
        {
            std::lock_guard lock(s_threadsMutex);
            threads = s_threads;
        }
        for (auto& t : threads)
        {
            if (!t->hostHandle)
                continue;
            if (SuspendThread(t->hostHandle) == DWORD(-1))
                continue;
            CONTEXT c{};
            c.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(t->hostHandle, &c))
            {
                LOGI("---- thread %u (%s) guest r1=%08X suspend=%d", t->id, t->threadName.c_str(), t->ctx ? t->ctx->r1.u32 : 0,
                     t->suspendCount.load());
                for (uint32_t i = 0; i < std::min<uint32_t>(t->waitCount, 4); i++)
                {
                    uint32_t h = t->waitObjects[i];
                    LOGI("     waiting on %08X type=%u signal=%d", h, r8(h), int32_t(r32(h + 4)));
                }
                STACKFRAME64 sf{};
                sf.AddrPC.Offset = c.Rip; sf.AddrPC.Mode = AddrModeFlat;
                sf.AddrFrame.Offset = c.Rbp; sf.AddrFrame.Mode = AddrModeFlat;
                sf.AddrStack.Offset = c.Rsp; sf.AddrStack.Mode = AddrModeFlat;
                for (int i = 0; i < 24 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), t->hostHandle, &sf, &c,
                                                      nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr); i++)
                    LOGI("     #%02d %s", i, symbolize(sf.AddrPC.Offset).c_str());
            }
            ResumeThread(t->hostHandle);
        }
    }

    uint64_t CallGuest(uint32_t address, std::initializer_list<uint64_t> args)
    {
        PPCContext* cur = CurrentContext();
        PPCContext saved = *cur;
        PPCContext& ctx = *cur;
        uint32_t i = 0;
        PPCRegister* regs[] = { &ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10 };
        for (uint64_t a : args)
            regs[i++]->u64 = a;
        // keep a red zone below the caller's stack pointer
        ctx.r1.u64 = (saved.r1.u32 - 0x200) & ~0xFull;
        (PPC_LOOKUP_FUNC(g_base, address))(ctx, g_base);
        uint64_t r3 = ctx.r3.u64;
        *cur = saved;
        return r3;
    }
}

using namespace rt;

// ---------------------------------------------------------------------------
// Imports
// ---------------------------------------------------------------------------

// ExCreateThread(handle*, stack_size, thread_id*, xapi_startup, start_address, start_context, flags)
GUEST_IMPORT(ExCreateThread)
{
    uint32_t handlePtr = ctx.r3.u32, stackSize = ctx.r4.u32, idPtr = ctx.r5.u32;
    uint32_t xapi = ctx.r6.u32, start = ctx.r7.u32, startCtx = ctx.r8.u32, flags = ctx.r9.u32;
    uint32_t id = 0;
    uint32_t h = CreateGuestThread(start, startCtx, xapi, stackSize, (flags & 1) != 0, &id);
    if (handlePtr) w32(handlePtr, h);
    if (idPtr) w32(idPtr, id);
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(ExTerminateThread)
{
    throw ThreadExit{ ctx.r3.u32 };
}

namespace rt
{
    extern std::atomic<uint32_t> g_dispatcherOwner;

    // Host code range of the recompiled functions: a thread whose instruction pointer is in
    // there holds no runtime/CRT locks and can be suspended safely.
    static std::pair<uint64_t, uint64_t> RecompiledCodeRange()
    {
        static const auto range = []
        {
            uint64_t lo = ~0ull, hi = 0;
            for (auto* m = PPCFuncMappings; m->guest; ++m)
            {
                lo = std::min(lo, uint64_t(m->host));
                hi = std::max(hi, uint64_t(m->host));
            }
            return std::pair{ lo, hi + 0x10000 };
        }();
        return range;
    }

    static bool TryHardSuspend(GuestThread& t)
    {
        auto [lo, hi] = RecompiledCodeRange();
        for (int attempt = 0; attempt < 200; attempt++)
        {
            if (SuspendThread(t.hostHandle) == DWORD(-1))
                return false;
            CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(t.hostHandle, &c) && c.Rip >= lo && c.Rip < hi &&
                g_dispatcherOwner.load() != GetThreadId(t.hostHandle))
                return true;
            ResumeThread(t.hostHandle);
            SwitchToThread();
        }
        return false;
    }

    void SetWaitDiagnostics(const uint32_t* headers, uint32_t count)
    {
        if (GuestThread* t = t_current)
        {
            for (uint32_t i = 0; i < std::min<uint32_t>(count, 4); i++)
                t->waitObjects[i] = headers[i];
            t->waitCount = count;
            if (count)
                t->waitEnters++;
        }
    }

    int ThreadPriority(GuestThread* t) { return t ? t->priority.load() : 0; }
    uint64_t ThreadWaitEnters(GuestThread* t) { return t ? t->waitEnters.load() : 0; }

    void HandoffTo(GuestThread* woken, uint64_t waitEntersAtWake)
    {
        GuestThread* me = t_current;
        if (!woken || woken == me || woken->priority.load() <= ThreadPriority(me))
            return;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
        while (woken->waitEnters.load() == waitEntersAtWake && std::chrono::steady_clock::now() < deadline)
            SwitchToThread();
    }

    static int HostPriorityFor(int increment)
    {
        if (increment >= 15) return THREAD_PRIORITY_TIME_CRITICAL;
        if (increment >= 2) return THREAD_PRIORITY_HIGHEST;
        if (increment == 1) return THREAD_PRIORITY_ABOVE_NORMAL;
        if (increment == 0) return THREAD_PRIORITY_NORMAL;
        if (increment == -1) return THREAD_PRIORITY_BELOW_NORMAL;
        if (increment > -15) return THREAD_PRIORITY_LOWEST;
        return THREAD_PRIORITY_IDLE;
    }

    GuestThread* ThreadByKThread(uint32_t kthread)
    {
        std::lock_guard lock(s_threadsMutex);
        for (auto& t : s_threads)
            if (t->kthread == kthread)
                return t.get();
        return nullptr;
    }

    // Cooperative suspension point (called from waits, sleeps and critical sections).
    void CheckSuspend()
    {
        GuestThread* t = t_current;
        if (!t || t->suspendCount.load() == 0)
            return;
        std::unique_lock lock(t->suspendMutex);
        t->suspendCv.wait(lock, [t] { return t->suspendCount.load() == 0; });
    }
}

GUEST_IMPORT(NtResumeThread)
{
    auto t = LookupHandleAs<GuestThread>(ctx.r3.u32);
    if (!t) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    int prev;
    {
        std::lock_guard lock(t->suspendMutex);
        prev = t->suspendCount.load();
        if (prev > 0 && --t->suspendCount == 0)
        {
            if (!t->started)
                t->resume.release();
            else if (t->hardSuspended)
            {
                t->hardSuspended = false;
                ResumeThread(t->hostHandle);
            }
            t->suspendCv.notify_all();
        }
    }
    LOGT("NtResumeThread(thread %u) prev=%d started=%d", t->id, prev, int(t->started));
    if (ctx.r4.u32) w32(ctx.r4.u32, uint32_t(prev));
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(NtSuspendThread)
{
    auto t = LookupHandleAs<GuestThread>(ctx.r3.u32);
    if (!t) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    int prev;
    {
        std::lock_guard lock(t->suspendMutex);
        prev = t->suspendCount++;
        if (prev == 0 && t->started && t.get() != CurrentThread() && t->hostHandle)
            t->hardSuspended = TryHardSuspend(*t); // otherwise suspends itself at the next CheckSuspend()
    }
    LOGT("NtSuspendThread(thread %u) prev=%d hard=%d", t->id, prev, int(t->hardSuspended));
    if (ctx.r4.u32) w32(ctx.r4.u32, uint32_t(prev));
    ctx.r3.u64 = STATUS_SUCCESS;
    if (t.get() == CurrentThread())
        CheckSuspend();
}

// KeSetBasePriorityThread(KTHREAD*, increment) -> previous increment
GUEST_IMPORT(KeSetBasePriorityThread)
{
    GuestThread* t = ThreadByKThread(ctx.r3.u32);
    if (!t) { ctx.r3.u64 = 0; return; }
    int prev = t->priority.exchange(int32_t(ctx.r4.u32));
    if (t->hostHandle)
        SetThreadPriority(t->hostHandle, HostPriorityFor(int32_t(ctx.r4.u32)));
    LOGI("Thread %u priority %d", t->id, int32_t(ctx.r4.u32));
    ctx.r3.u64 = uint32_t(prev);
}

GUEST_IMPORT(KeQueryBasePriorityThread)
{
    GuestThread* t = ThreadByKThread(ctx.r3.u32);
    ctx.r3.u64 = uint32_t(t ? t->priority.load() : 0);
}
GUEST_IMPORT(KeSetDisableBoostThread) { ctx.r3.u64 = 0; }
GUEST_IMPORT(KeSetAffinityThread)
{
    if (ctx.r5.u32) w32(ctx.r5.u32, 0x3F);
    ctx.r3.u64 = 0x3F;
}
GUEST_IMPORT(KeGetCurrentProcessType) { ctx.r3.u64 = 1; /* title process */ }
GUEST_IMPORT(KeEnterCriticalRegion) {}
GUEST_IMPORT(KeLeaveCriticalRegion) {}
GUEST_IMPORT(KeEnableFpuExceptions) {}

// KeDelayExecutionThread(mode, alertable, interval*)
GUEST_IMPORT(KeDelayExecutionThread)
{
    bool alertable = ctx.r4.u32 != 0;
    int64_t interval = int64_t(r64(ctx.r5.u32));
    int64_t rel = interval < 0 ? -interval : std::max<int64_t>(0, interval - int64_t(SystemTime100ns()));

    if (alertable && DeliverApcs()) { ctx.r3.u64 = STATUS_USER_APC; return; }
    if (rel == 0)
    {
        // (Sleeping 1 ms here instead changes the title's timing: the intro movies cut short.)
        std::this_thread::yield();
    }
    else if (!alertable)
    {
        std::this_thread::sleep_for(std::chrono::nanoseconds(rel * 100));
    }
    else
    {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(rel * 100);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (HasPendingApcs())
                break;
            auto slice = std::min<std::chrono::steady_clock::duration>(deadline - std::chrono::steady_clock::now(),
                                                                       std::chrono::milliseconds(1));
            std::this_thread::sleep_for(slice);
        }
    }
    if (alertable && DeliverApcs()) { ctx.r3.u64 = STATUS_USER_APC; return; }
    CheckSuspend();
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ---- dynamic TLS (KeTlsAlloc etc.) ----
GUEST_IMPORT(KeTlsAlloc)
{
    std::lock_guard lock(s_tlsMutex);
    for (uint32_t i = 0; i < 64; i++)
    {
        if (!(s_tlsUsed & (1ull << i)))
        {
            s_tlsUsed |= 1ull << i;
            ctx.r3.u64 = i;
            return;
        }
    }
    ctx.r3.u64 = 0xFFFFFFFF;
}

GUEST_IMPORT(KeTlsFree)
{
    std::lock_guard lock(s_tlsMutex);
    if (ctx.r3.u32 < 64) s_tlsUsed &= ~(1ull << ctx.r3.u32);
    ctx.r3.u64 = 1;
}

GUEST_IMPORT(KeTlsGetValue)
{
    auto* t = CurrentThread();
    ctx.r3.u64 = (t && ctx.r3.u32 < 64) ? t->tlsSlots[ctx.r3.u32] : 0;
}

GUEST_IMPORT(KeTlsSetValue)
{
    auto* t = CurrentThread();
    if (t && ctx.r3.u32 < 64) { t->tlsSlots[ctx.r3.u32] = ctx.r4.u32; ctx.r3.u64 = 1; }
    else ctx.r3.u64 = 0;
}

// ObLookupThreadByThreadId(thread_id, out_object*)
GUEST_IMPORT(ObLookupThreadByThreadId)
{
    std::lock_guard lock(s_threadsMutex);
    for (auto& t : s_threads)
    {
        if (t->id == ctx.r3.u32)
        {
            w32(ctx.r4.u32, t->kthread);
            ctx.r3.u64 = STATUS_SUCCESS;
            return;
        }
    }
    ctx.r3.u64 = STATUS_INVALID_PARAMETER;
}

// ObReferenceObjectByHandle(handle, object_type, out_object*)
GUEST_IMPORT(ObReferenceObjectByHandle)
{
    uint32_t header = HandleToHeader(ctx.r3.u32);
    if (!header) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    if (ctx.r5.u32) w32(ctx.r5.u32, header);
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(ObDereferenceObject) { ctx.r3.u64 = 0; }
