#pragma once
#include "../common.h"

#include <memory>
#include <string>

namespace rt
{
    // X_DISPATCHER_HEADER (guest memory, big-endian)
    //   0x0 u8 type, 0x1 u8 absolute, 0x2 u8 size, 0x3 u8 inserted
    //   0x4 be<int32> signal_state
    //   0x8 LIST_ENTRY wait_list
    enum DispatcherType : uint8_t
    {
        kNotificationEvent = 0,
        kSynchronizationEvent = 1,
        kMutant = 2,
        kProcess = 3,
        kQueue = 4,
        kSemaphore = 5,
        kThread = 6,
        kNotificationTimer = 8,
        kSynchronizationTimer = 9,
    };

    // All dispatcher state transitions happen under this lock; waiters sleep on a global condvar.
    void DispatcherLock();
    void DispatcherUnlock();
    void DispatcherNotifyAll();

    struct DispatcherGuard
    {
        DispatcherGuard() { DispatcherLock(); }
        ~DispatcherGuard() { DispatcherUnlock(); }
    };

    void InitDispatcherHeader(uint32_t header, uint8_t type, int32_t signalState);
    int32_t SetEvent(uint32_t header);    // returns previous state
    // Synchronization event whose sets are counted (semaphore-like) instead of coalesced.
    int32_t SetCountingEvent(uint32_t header);
    int32_t ResetEvent(uint32_t header);
    int32_t PulseEvent(uint32_t header);
    // Returns previous count, or -1 if the limit would be exceeded.
    int32_t ReleaseSemaphore(uint32_t header, int32_t count);
    void SignalObject(uint32_t header);   // threads/timers: set signal_state = 1, wake waiters
    void ReleaseMutant(uint32_t header);
    void DispatcherRecheck();             // re-evaluate waiters after external state changes

    // Timeout: guest pointer to be<int64> in 100ns units (negative = relative, positive = absolute
    // system time), 0 pointer = infinite.
    // waitAll: wait for all objects; otherwise any. Returns NTSTATUS (STATUS_SUCCESS + index, STATUS_TIMEOUT).
    // alertable: queued user APCs are delivered and STATUS_USER_APC (0xC0) is returned.
    uint32_t WaitForObjects(const uint32_t* headers, uint32_t count, bool waitAll, uint32_t timeoutPtr, bool alertable = false);

    // ---- handles ----
    struct KernelObject
    {
        virtual ~KernelObject() = default;
        virtual const char* TypeName() const = 0;
        uint32_t header = 0;   // guest dispatcher header, 0 if not waitable
        std::string name;
    };

    struct DispatcherObject : KernelObject
    {
        const char* TypeName() const override { return "dispatcher"; }
        bool ownsHeader = false;
        ~DispatcherObject() override;
    };

    uint32_t CreateHandle(std::shared_ptr<KernelObject> object);
    std::shared_ptr<KernelObject> LookupHandle(uint32_t handle);
    template <typename T>
    std::shared_ptr<T> LookupHandleAs(uint32_t handle) { return std::dynamic_pointer_cast<T>(LookupHandle(handle)); }
    bool CloseHandle(uint32_t handle);
    uint32_t DuplicateHandle(uint32_t handle);
    // Named objects (NtCreateEvent with a name, ObCreateSymbolicLink...)
    std::shared_ptr<KernelObject> FindNamedObject(const std::string& name);

    // Resolves a handle to its dispatcher header (handles threads, events, files...). 0 if not waitable.
    uint32_t HandleToHeader(uint32_t handle);

    // Host time helpers
    uint64_t SystemTime100ns();     // FILETIME (UTC)
    uint64_t InterruptTime100ns();  // monotonic
}
