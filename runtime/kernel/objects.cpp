#include "objects.h"
#include "thread.h"
#include "../memory.h"

#include <chrono>
#include <condition_variable>
#include <list>
#include <mutex>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace rt
{
    // ------------------------------------------------------------------
    // Dispatcher
    // ------------------------------------------------------------------
    static std::mutex s_dispatcherMutex;
    static std::condition_variable s_dispatcherCv;
    static thread_local int s_lockDepth = 0;

    // Host thread id currently holding the dispatcher lock (0 if none); used so that
    // NtSuspendThread never freezes a thread while it holds runtime locks.
    std::atomic<uint32_t> g_dispatcherOwner{ 0 };

    // The lock is recursive per thread via a depth counter so helpers can nest.
    void DispatcherLock()
    {
        if (s_lockDepth++ == 0)
        {
            s_dispatcherMutex.lock();
            g_dispatcherOwner = GetCurrentThreadId();
        }
    }

    void DispatcherUnlock()
    {
        if (--s_lockDepth == 0)
        {
            g_dispatcherOwner = 0;
            s_dispatcherMutex.unlock();
        }
    }

    void DispatcherNotifyAll() { s_dispatcherCv.notify_all(); }

    static uint8_t HdrType(uint32_t h) { return r8(h); }
    static int32_t HdrSignal(uint32_t h) { return int32_t(r32(h + 4)); }
    static void HdrSetSignal(uint32_t h, int32_t v) { w32(h + 4, uint32_t(v)); }

    void InitDispatcherHeader(uint32_t header, uint8_t type, int32_t signalState)
    {
        w8(header + 0, type);
        w8(header + 1, 0);
        w8(header + 2, 0);
        w8(header + 3, 0);
        HdrSetSignal(header, signalState);
        // empty wait list points to itself
        w32(header + 8, header + 8);
        w32(header + 12, header + 8);
    }

    // ------------------------------------------------------------------
    // Wait queue. As in the real kernel, signaling an object immediately satisfies waiting
    // threads in FIFO order (a synchronization event set while a thread waits is consumed by
    // that thread at set time, so a second set is not lost).
    // ------------------------------------------------------------------
    struct WaitBlock
    {
        const uint32_t* headers;
        uint32_t count;
        bool waitAll;
        uint32_t kthread;
        GuestThread* thread;
        int satisfied = -1;   // index of the object that satisfied the wait
    };
    static std::list<WaitBlock*> s_waiters;

    // Threads woken by the current thread's last signal (for priority handoff).
    struct Woken { GuestThread* thread; uint64_t enters; };
    static thread_local std::vector<Woken> t_woken;

    static void HandoffWoken()
    {
        if (s_lockDepth != 0 || t_woken.empty())
            return;
        auto list = std::move(t_woken);
        t_woken.clear();
        for (auto& w : list)
            HandoffTo(w.thread, w.enters);
    }

    static bool IsSignaledFor(uint32_t h, uint32_t kthread)
    {
        if (HdrType(h) == kMutant)
            return HdrSignal(h) > 0 || r32(h + 0x18) == kthread;
        return HdrSignal(h) > 0;
    }

    // "Counting" synchronization events: sets are counted instead of coalesced (used for
    // titles that use auto-reset events as counters and rely on console scheduling).
    static std::unordered_map<uint32_t, int32_t> s_countingEvents;

    // Consume the signal on behalf of the waiting thread.
    static void AcquireFor(uint32_t h, uint32_t kthread)
    {
        switch (HdrType(h))
        {
        case kSynchronizationEvent:
            if (auto it = s_countingEvents.find(h); it != s_countingEvents.end())
            {
                if (it->second > 0)
                    it->second--;
                HdrSetSignal(h, it->second > 0 ? 1 : 0);
                break;
            }
            HdrSetSignal(h, 0);
            break;
        case kSynchronizationTimer:
            HdrSetSignal(h, 0);
            break;
        case kSemaphore:
            HdrSetSignal(h, HdrSignal(h) - 1);
            break;
        case kMutant:
            HdrSetSignal(h, HdrSignal(h) - 1);
            w32(h + 0x18, kthread);
            break;
        default:
            break;
        }
    }

    static bool TrySatisfy(WaitBlock& wb)
    {
        if (wb.waitAll)
        {
            for (uint32_t i = 0; i < wb.count; i++)
                if (!IsSignaledFor(wb.headers[i], wb.kthread))
                    return false;
            for (uint32_t i = 0; i < wb.count; i++)
                AcquireFor(wb.headers[i], wb.kthread);
            wb.satisfied = 0;
            return true;
        }
        for (uint32_t i = 0; i < wb.count; i++)
        {
            if (IsSignaledFor(wb.headers[i], wb.kthread))
            {
                AcquireFor(wb.headers[i], wb.kthread);
                wb.satisfied = int(i);
                return true;
            }
        }
        return false;
    }

    // Grants signaled objects to queued waiters (FIFO). Dispatcher lock must be held.
    static void WakeWaiters()
    {
        bool any = false;
        for (auto it = s_waiters.begin(); it != s_waiters.end();)
        {
            if (TrySatisfy(**it))
            {
                if ((*it)->thread)
                    t_woken.push_back({ (*it)->thread, ThreadWaitEnters((*it)->thread) });
                it = s_waiters.erase(it);
                any = true;
            }
            else
                ++it;
        }
        if (any)
            s_dispatcherCv.notify_all();
    }

    int32_t SetEvent(uint32_t header)
    {
        int32_t prev;
        {
            DispatcherGuard g;
            prev = HdrSignal(header);
            HdrSetSignal(header, 1);
            WakeWaiters();
        }
        HandoffWoken();
        return prev;
    }

    int32_t ResetEvent(uint32_t header)
    {
        DispatcherGuard g;
        int32_t prev = HdrSignal(header);
        HdrSetSignal(header, 0);
        if (auto it = s_countingEvents.find(header); it != s_countingEvents.end())
            it->second = 0;
        return prev;
    }

    int32_t SetCountingEvent(uint32_t header)
    {
        int32_t prev;
        {
            DispatcherGuard g;
            prev = HdrSignal(header);
            if (HdrType(header) == kSynchronizationEvent)
            {
                int32_t& count = s_countingEvents[header];
                // if the guest reset the event behind our back, resync the count
                if (prev <= 0)
                    count = 0;
                count++;
            }
            HdrSetSignal(header, 1);
            WakeWaiters();
        }
        HandoffWoken();
        return prev;
    }

    // Releases current waiters, then leaves the event non-signaled.
    int32_t PulseEvent(uint32_t header)
    {
        int32_t prev;
        {
            DispatcherGuard g;
            prev = HdrSignal(header);
            HdrSetSignal(header, 1);
            WakeWaiters();
            HdrSetSignal(header, 0);
        }
        HandoffWoken();
        return prev;
    }

    int32_t ReleaseSemaphore(uint32_t header, int32_t count)
    {
        int32_t prev;
        {
            DispatcherGuard g;
            prev = HdrSignal(header);
            int32_t limit = int32_t(r32(header + 0x10));
            if (int64_t(prev) + count > limit)
                return -1;
            HdrSetSignal(header, prev + count);
            WakeWaiters();
        }
        HandoffWoken();
        return prev;
    }

    void ReleaseMutant(uint32_t header)
    {
        {
            DispatcherGuard g;
            int32_t s = HdrSignal(header) + 1;
            HdrSetSignal(header, s);
            if (s > 0)
                w32(header + 0x18, 0);
            WakeWaiters();
        }
        HandoffWoken();
    }

    void SignalObject(uint32_t header)
    {
        {
            DispatcherGuard g;
            HdrSetSignal(header, 1);
            WakeWaiters();
        }
        t_woken.clear(); // thread exit / timer: no handoff
    }

    void DispatcherRecheck()
    {
        DispatcherGuard g;
        WakeWaiters();
    }

    uint64_t InterruptTime100ns()
    {
        static const auto start = std::chrono::steady_clock::now();
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count() / 100);
    }

    uint64_t SystemTime100ns()
    {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    }

    uint32_t WaitForObjects(const uint32_t* headers, uint32_t count, bool waitAll, uint32_t timeoutPtr, bool alertable)
    {
        if (alertable && DeliverApcs())
            return STATUS_USER_APC;
        SetWaitDiagnostics(headers, count);
        struct ClearDiag { ~ClearDiag() { SetWaitDiagnostics(nullptr, 0); } } clearDiag;
        using clock = std::chrono::steady_clock;
        bool infinite = timeoutPtr == 0;
        clock::time_point deadline{};
        if (!infinite)
        {
            int64_t t = int64_t(r64(timeoutPtr));
            int64_t rel100ns = t < 0 ? -t : std::max<int64_t>(0, t - int64_t(SystemTime100ns()));
            deadline = clock::now() + std::chrono::nanoseconds(rel100ns * 100);
        }

        std::unique_lock lock(s_dispatcherMutex);
        s_lockDepth++;
        g_dispatcherOwner = GetCurrentThreadId();

        WaitBlock wb{ headers, count, waitAll, CurrentKThread(), CurrentThread() };
        uint32_t result;
        if (TrySatisfy(wb))
        {
            result = STATUS_SUCCESS + uint32_t(wb.satisfied);
        }
        else
        {
            s_waiters.push_back(&wb);
            for (;;)
            {
                if (wb.satisfied >= 0)
                {
                    result = STATUS_SUCCESS + uint32_t(wb.satisfied);
                    break;
                }
                if (alertable && HasPendingApcs())
                {
                    s_waiters.remove(&wb);
                    result = STATUS_USER_APC;
                    break;
                }
                if (!infinite && clock::now() >= deadline)
                {
                    s_waiters.remove(&wb);
                    result = STATUS_TIMEOUT;
                    break;
                }
                // Periodic wake: safety net for objects whose state guest code changed
                // directly in memory (no set call to wake us).
                auto slice = clock::now() + std::chrono::milliseconds(5);
                if (!infinite && deadline < slice)
                    slice = deadline;
                g_dispatcherOwner = 0;
                s_dispatcherCv.wait_until(lock, slice);
                g_dispatcherOwner = GetCurrentThreadId();
                if (wb.satisfied < 0 && TrySatisfy(wb))
                    s_waiters.remove(&wb);
            }
        }

        s_lockDepth--;
        g_dispatcherOwner = 0;
        lock.unlock();
        if (result == STATUS_USER_APC)
            DeliverApcs();
        CheckSuspend();
        return result;
    }

    // ------------------------------------------------------------------
    // Handles
    // ------------------------------------------------------------------
    static std::mutex s_handleMutex;
    static std::unordered_map<uint32_t, std::shared_ptr<KernelObject>> s_handles;
    static uint32_t s_nextHandle = 0xF8000004;

    DispatcherObject::~DispatcherObject()
    {
        if (ownsHeader && header)
            FreeSystem(header);
    }

    uint32_t CreateHandle(std::shared_ptr<KernelObject> object)
    {
        std::lock_guard lock(s_handleMutex);
        uint32_t h = s_nextHandle;
        s_nextHandle += 4;
        s_handles[h] = std::move(object);
        return h;
    }

    std::shared_ptr<KernelObject> LookupHandle(uint32_t handle)
    {
        if (handle == 0xFFFFFFFE) // NtCurrentThread()
        {
            extern std::shared_ptr<KernelObject> CurrentThreadObject();
            return CurrentThreadObject();
        }
        std::lock_guard lock(s_handleMutex);
        auto it = s_handles.find(handle);
        return it == s_handles.end() ? nullptr : it->second;
    }

    bool CloseHandle(uint32_t handle)
    {
        std::lock_guard lock(s_handleMutex);
        return s_handles.erase(handle) != 0;
    }

    uint32_t DuplicateHandle(uint32_t handle)
    {
        auto obj = LookupHandle(handle);
        return obj ? CreateHandle(obj) : 0;
    }

    std::shared_ptr<KernelObject> FindNamedObject(const std::string& name)
    {
        std::lock_guard lock(s_handleMutex);
        for (auto& [h, obj] : s_handles)
            if (!obj->name.empty() && _stricmp(obj->name.c_str(), name.c_str()) == 0)
                return obj;
        return nullptr;
    }

    uint32_t HandleToHeader(uint32_t handle)
    {
        auto obj = LookupHandle(handle);
        return obj ? obj->header : 0;
    }
}
