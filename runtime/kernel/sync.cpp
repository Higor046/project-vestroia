#include "objects.h"
#include "thread.h"
#include "../memory.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>

using namespace rt;

namespace rt
{
    // OBJECT_ATTRIBUTES { be<u32> root_directory; be<u32> name (ANSI_STRING*); be<u32> attributes }
    // ANSI_STRING { be<u16> length; be<u16> maximum_length; be<u32> buffer }
    std::string ReadAnsiString(uint32_t ansiString)
    {
        if (!ansiString)
            return {};
        uint16_t len = r16(ansiString);
        uint32_t buf = r32(ansiString + 4);
        if (!buf)
            return {};
        return std::string(g2h<const char>(buf), len);
    }

    std::string ReadObjectAttributesName(uint32_t objectAttributes)
    {
        return objectAttributes ? ReadAnsiString(r32(objectAttributes + 4)) : std::string{};
    }

    static uint32_t NewDispatcherHandle(uint8_t type, int32_t signal, uint32_t objectAttributes, uint32_t extraSize = 0)
    {
        auto obj = std::make_shared<DispatcherObject>();
        obj->header = AllocSystem(0x20 + extraSize);
        obj->ownsHeader = true;
        obj->name = ReadObjectAttributesName(objectAttributes);
        InitDispatcherHeader(obj->header, type, signal);
        return CreateHandle(obj);
    }

    static inline std::atomic_ref<uint32_t> GuestAtomic32(uint32_t address)
    {
        return std::atomic_ref<uint32_t>(*g2h<uint32_t>(address));
    }

    std::string SymbolizeHost(uint64_t address);

    // Synchronization trace (BAKUGAN_TRACE_SYNC_AFTER=<seconds>): logs every event set/wait
    // with the recompiled caller, after the given time.
    void SyncTrace(const char* op, uint32_t object, void* ret)
    {
        static const double after = []
        {
            const char* e = getenv("BAKUGAN_TRACE_SYNC_AFTER");
            return e ? atof(e) : -1.0;
        }();
        if (after < 0)
            return;
        static const auto start = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() < after)
            return;
        LOGI("SYNC %-10s %08X type=%u sig=%d by %s", op, object, object ? r8(object) : 0,
             object ? int32_t(r32(object + 4)) : 0, SymbolizeHost(uint64_t(ret)).c_str());
    }
}
#define SYNC_TRACE(op, obj) SyncTrace(op, obj, _ReturnAddress())

// ---------------------------------------------------------------------------
// Events / semaphores by handle
// ---------------------------------------------------------------------------

// NtCreateEvent(handle*, obj_attrs, event_type, initial_state)
GUEST_IMPORT(NtCreateEvent)
{
    std::string name = ReadObjectAttributesName(ctx.r4.u32);
    if (!name.empty())
    {
        if (auto existing = FindNamedObject(name))
        {
            w32(ctx.r3.u32, CreateHandle(existing));
            ctx.r3.u64 = STATUS_OBJECT_NAME_COLLISION;
            return;
        }
    }
    // event_type: 0 = NotificationEvent (manual reset), 1 = SynchronizationEvent (auto reset)
    uint8_t type = ctx.r5.u32 ? kSynchronizationEvent : kNotificationEvent;
    w32(ctx.r3.u32, NewDispatcherHandle(type, ctx.r6.u32 ? 1 : 0, ctx.r4.u32));
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(NtSetEvent)
{
    uint32_t h = HandleToHeader(ctx.r3.u32);
    if (!h) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    SYNC_TRACE("NtSetEvent", h);
    int32_t prev = SetEvent(h);
    if (ctx.r4.u32) w32(ctx.r4.u32, uint32_t(prev));
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(NtClearEvent)
{
    uint32_t h = HandleToHeader(ctx.r3.u32);
    if (!h) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    SYNC_TRACE("NtClearEvt", h);
    ResetEvent(h);
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(NtPulseEvent)
{
    uint32_t h = HandleToHeader(ctx.r3.u32);
    if (!h) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    SYNC_TRACE("NtPulse", h);
    int32_t prev = PulseEvent(h);
    if (ctx.r4.u32) w32(ctx.r4.u32, uint32_t(prev));
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtCreateSemaphore(handle*, obj_attrs, initial_count, maximum_count)
GUEST_IMPORT(NtCreateSemaphore)
{
    uint32_t handle = NewDispatcherHandle(kSemaphore, int32_t(ctx.r5.u32), ctx.r4.u32);
    w32(HandleToHeader(handle) + 0x10, ctx.r6.u32);
    w32(ctx.r3.u32, handle);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtReleaseSemaphore(handle, release_count, previous_count*)
GUEST_IMPORT(NtReleaseSemaphore)
{
    uint32_t h = HandleToHeader(ctx.r3.u32);
    if (!h) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    int32_t prev = ReleaseSemaphore(h, int32_t(ctx.r4.u32));
    if (prev < 0) { ctx.r3.u64 = STATUS_SEMAPHORE_LIMIT_EXCEEDED; return; }
    if (ctx.r5.u32) w32(ctx.r5.u32, uint32_t(prev));
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtWaitForSingleObjectEx(handle, wait_mode, alertable, timeout*)
GUEST_IMPORT(NtWaitForSingleObjectEx)
{
    uint32_t h = HandleToHeader(ctx.r3.u32);
    if (!h) { LOGW("NtWaitForSingleObjectEx: invalid handle %08X", ctx.r3.u32); ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    SYNC_TRACE("NtWait", h);
    ctx.r3.u64 = WaitForObjects(&h, 1, false, ctx.r6.u32, ctx.r5.u32 != 0);
    SYNC_TRACE("NtWait-ok", h);
}

// NtWaitForMultipleObjectsEx(count, handles*, wait_type, wait_mode, alertable, timeout*)
GUEST_IMPORT(NtWaitForMultipleObjectsEx)
{
    uint32_t count = ctx.r3.u32;
    std::vector<uint32_t> headers(count);
    for (uint32_t i = 0; i < count; i++)
    {
        headers[i] = HandleToHeader(r32(ctx.r4.u32 + i * 4));
        if (!headers[i]) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    }
    // wait_type: 0 = WaitAll, 1 = WaitAny
    ctx.r3.u64 = WaitForObjects(headers.data(), count, ctx.r5.u32 == 0, ctx.r8.u32, ctx.r7.u32 != 0);
}

// NtSignalAndWaitForSingleObjectEx(signal_handle, wait_handle, mode, alertable, timeout*)
GUEST_IMPORT(NtSignalAndWaitForSingleObjectEx)
{
    uint32_t s = HandleToHeader(ctx.r3.u32);
    uint32_t w = HandleToHeader(ctx.r4.u32);
    if (!s || !w) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    switch (r8(s))
    {
    case kSemaphore: ReleaseSemaphore(s, 1); break;
    case kMutant: ReleaseMutant(s); break;
    default: SetEvent(s); break;
    }
    ctx.r3.u64 = WaitForObjects(&w, 1, false, ctx.r7.u32, ctx.r6.u32 != 0);
}

GUEST_IMPORT(NtClose)
{
    ctx.r3.u64 = CloseHandle(ctx.r3.u32) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}

// NtDuplicateObject(handle, out_handle*, options)
GUEST_IMPORT(NtDuplicateObject)
{
    uint32_t nh = DuplicateHandle(ctx.r3.u32);
    if (!nh) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    if (ctx.r4.u32) w32(ctx.r4.u32, nh);
    if (ctx.r5.u32 & 1) CloseHandle(ctx.r3.u32); // DUPLICATE_CLOSE_SOURCE
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ObOpenObjectByName(obj_attrs, object_type, unk, handle*)
GUEST_IMPORT(ObOpenObjectByName)
{
    std::string name = ReadObjectAttributesName(ctx.r3.u32);
    auto obj = FindNamedObject(name);
    if (!obj) { ctx.r3.u64 = STATUS_OBJECT_NAME_NOT_FOUND; return; }
    w32(ctx.r6.u32, CreateHandle(obj));
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ObOpenObjectByPointer(object, object_type, handle*)
GUEST_IMPORT(ObOpenObjectByPointer)
{
    auto obj = std::make_shared<DispatcherObject>();
    obj->header = ctx.r3.u32;
    w32(ctx.r5.u32, CreateHandle(obj));
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------
// Dispatcher objects by pointer (KEVENT etc. living in guest memory)
// ---------------------------------------------------------------------------

// KeSetEvent(event*, increment, wait) -> previous state
GUEST_IMPORT(KeSetEvent)
{
    if (g_traceImports)
    {
        static std::atomic<int> left{ 40 };
        if (left-- > 0)
            LOGT("KeSetEvent(%08X type=%u)", ctx.r3.u32, r8(ctx.r3.u32));
    }
    SYNC_TRACE("KeSetEvent", ctx.r3.u32);
    ctx.r3.u64 = uint32_t(SetEvent(ctx.r3.u32));
}
GUEST_IMPORT(KeResetEvent) { SYNC_TRACE("KeReset", ctx.r3.u32); ctx.r3.u64 = uint32_t(ResetEvent(ctx.r3.u32)); }

// KeWaitForSingleObject(object*, reason, mode, alertable, timeout*)
GUEST_IMPORT(KeWaitForSingleObject)
{
    uint32_t h = ctx.r3.u32;
    SYNC_TRACE("KeWait", h);
    ctx.r3.u64 = WaitForObjects(&h, 1, false, ctx.r7.u32, ctx.r6.u32 != 0);
    SYNC_TRACE("KeWait-ok", h);
}

// KeWaitForMultipleObjects(count, objects**, wait_type, reason, mode, alertable, timeout*, wait_blocks)
GUEST_IMPORT(KeWaitForMultipleObjects)
{
    uint32_t count = ctx.r3.u32;
    std::vector<uint32_t> headers(count);
    for (uint32_t i = 0; i < count; i++)
        headers[i] = r32(ctx.r4.u32 + i * 4);
    if (g_traceImports)
    {
        static std::atomic<int> left{ 40 };
        if (left-- > 0)
        {
            std::string s;
            char b[64];
            for (uint32_t i = 0; i < count; i++)
            {
                snprintf(b, sizeof(b), " [%08X type=%u sig=%d]", headers[i], r8(headers[i]), int32_t(r32(headers[i] + 4)));
                s += b;
            }
            LOGT("KeWaitForMultipleObjects(%u, %s, timeout=%08X)%s", count, ctx.r5.u32 ? "any" : "all", ctx.r9.u32, s.c_str());
        }
    }
    ctx.r3.u64 = WaitForObjects(headers.data(), count, ctx.r5.u32 == 0, ctx.r9.u32, ctx.r8.u32 != 0);
}

// ---------------------------------------------------------------------------
// Spin locks (guest u32: 0 = free, otherwise owner KTHREAD)
// ---------------------------------------------------------------------------
static void SpinAcquire(uint32_t lock)
{
    auto a = GuestAtomic32(lock);
    uint32_t me = __builtin_bswap32(CurrentKThread() | 1);
    for (int spins = 0;; spins++)
    {
        uint32_t expected = 0;
        if (a.compare_exchange_weak(expected, me, std::memory_order_acquire))
            return;
        if (spins > 64)
            std::this_thread::yield();
    }
}

static void SpinRelease(uint32_t lock)
{
    GuestAtomic32(lock).store(0, std::memory_order_release);
}

GUEST_IMPORT(KfAcquireSpinLock) { SpinAcquire(ctx.r3.u32); ctx.r3.u64 = 0; /* old irql */ }
GUEST_IMPORT(KfReleaseSpinLock) { SpinRelease(ctx.r3.u32); }
GUEST_IMPORT(KeAcquireSpinLockAtRaisedIrql) { SpinAcquire(ctx.r3.u32); }
GUEST_IMPORT(KeReleaseSpinLockFromRaisedIrql) { SpinRelease(ctx.r3.u32); }

// ---------------------------------------------------------------------------
// Critical sections
// RTL_CRITICAL_SECTION: 0x00 DISPATCHER_HEADER (type, spin_count_div_256 at +1, ...)
//                       0x10 be<i32> lock_count, 0x14 be<i32> recursion_count, 0x18 be<u32> owning_thread
// ---------------------------------------------------------------------------
static void CsInit(uint32_t cs, uint32_t spin)
{
    w8(cs + 0, 1);
    w8(cs + 1, uint8_t((spin + 255) / 256));
    w32(cs + 4, 0);
    w32(cs + 8, cs + 8);
    w32(cs + 12, cs + 8);
    w32(cs + 0x10, uint32_t(-1));
    w32(cs + 0x14, 0);
    w32(cs + 0x18, 0);
}

GUEST_IMPORT(RtlInitializeCriticalSection) { CsInit(ctx.r3.u32, 0); }
GUEST_IMPORT(RtlInitializeCriticalSectionAndSpinCount) { CsInit(ctx.r3.u32, ctx.r4.u32); ctx.r3.u64 = STATUS_SUCCESS; }

static bool CsTryEnter(uint32_t cs, uint32_t meBe)
{
    auto owner = GuestAtomic32(cs + 0x18);
    uint32_t cur = owner.load(std::memory_order_acquire);
    if (cur == meBe)
    {
        w32(cs + 0x14, r32(cs + 0x14) + 1);
        GuestAtomic32(cs + 0x10).store(__builtin_bswap32(r32(cs + 0x10) + 1));
        return true;
    }
    uint32_t expected = 0;
    if (owner.compare_exchange_strong(expected, meBe, std::memory_order_acquire))
    {
        w32(cs + 0x14, 1);
        GuestAtomic32(cs + 0x10).store(__builtin_bswap32(r32(cs + 0x10) + 1));
        return true;
    }
    return false;
}

namespace rt { std::string SymbolizeHost(uint64_t address); }
static uint32_t s_watchCs = []
{
    const char* e = getenv("BAKUGAN_WATCH_CS");
    return e ? uint32_t(strtoul(e, nullptr, 16)) : 0u;
}();
static std::atomic<int> s_watchLeft{ 300 };

GUEST_IMPORT(RtlEnterCriticalSection)
{
    uint32_t cs = ctx.r3.u32;
    if (cs == s_watchCs && s_watchLeft-- > 0)
        LOGI("CS %08X ENTER t%u rec=%d from %s", cs, CurrentThreadId(), int32_t(r32(cs + 0x14)),
             SymbolizeHost(uint64_t(_ReturnAddress())).c_str());
    uint32_t me = __builtin_bswap32(CurrentKThread());
    CheckSuspend();
    auto start = std::chrono::steady_clock::now();
    bool reported = false;
    for (int spins = 0; !CsTryEnter(cs, me); spins++)
    {
        if (spins < 256)
            _mm_pause();
        else if (spins < 1024)
            std::this_thread::yield();
        else
            Sleep(0);
        if (!reported && (spins & 0x3FF) == 0 && std::chrono::steady_clock::now() - start > std::chrono::seconds(2))
        {
            reported = true;
            uint32_t owner = r32(cs + 0x18);
            LOGW("RtlEnterCriticalSection(%08X): thread %u waiting >2s; owner KTHREAD=%08X (thread %u) recursion=%d",
                 cs, CurrentThreadId(), owner, owner ? r32(owner + 0x14C) : 0, int32_t(r32(cs + 0x14)));
        }
    }
}

GUEST_IMPORT(RtlTryEnterCriticalSection)
{
    ctx.r3.u64 = CsTryEnter(ctx.r3.u32, __builtin_bswap32(CurrentKThread())) ? 1 : 0;
}

GUEST_IMPORT(RtlLeaveCriticalSection)
{
    uint32_t cs = ctx.r3.u32;
    if (cs == s_watchCs && s_watchLeft-- > 0)
        LOGI("CS %08X LEAVE t%u rec=%d from %s", cs, CurrentThreadId(), int32_t(r32(cs + 0x14)),
             SymbolizeHost(uint64_t(_ReturnAddress())).c_str());
    GuestAtomic32(cs + 0x10).store(__builtin_bswap32(r32(cs + 0x10) - 1));
    uint32_t rec = r32(cs + 0x14) - 1;
    w32(cs + 0x14, rec);
    if (rec == 0)
        GuestAtomic32(cs + 0x18).store(0, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Mid-asm hooks (config/bakugan.toml): lost wake-up in the game's loading threads
// ---------------------------------------------------------------------------
// Both threads loop over: take a request if the flag is set, else NtClearEvent + infinite wait. The requester sets
// the flag, then signals the event, so a signal that comes right before the clear is wiped and the thread sleeps on
// a request it never saw. The hooks run between the clear and the wait, with the same test as the loop: a request
// made before the clear is seen here, one made after it signals the event.
static std::atomic<int> s_savedWakes{ 0 };

static bool HasRequest(uint32_t self, uint32_t request, uint32_t busy, uint32_t quit, const char* name)
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (r8(self + quit) == 1)
        return true;
    if (r8(self + busy) != 0 || r8(self + request) != 1)
        return false;
    int n = ++s_savedWakes;
    if (n <= 5 || n % 100 == 0)
        LOGI("Loading: %s had a request right before sleeping (%d so far)", name, n);
    return true;
}

bool BuilderHasRequestHook(PPCRegister& self) { return HasRequest(self.u32, 76, 77, 79, "builder thread"); }
bool ReaderHasRequestHook(PPCRegister& self) { return HasRequest(self.u32, 77, 78, 80, "reader thread"); }

// `busy` was just read from the thread's "busy" mark, which can be stale: signal it anyway.
void AlwaysWakeHook(PPCRegister& busy)
{
    busy.u64 = 0;
}
