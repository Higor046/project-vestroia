#pragma once
#include "common.h"

namespace rt
{
    // Guest address space layout (mirrors the Xbox 360, as set up by xe::Memory):
    //   0x40000000-0x7EFFFFFF  virtual, 64 KB pages  (NtAllocateVirtualMemory)
    //   0x7F000000-0x7FFFFFFF  GPU writeback/MMIO (GPU registers at 0x7FC80000, polled as plain memory)
    //   0x82000000-0x83FFFFFF  XEX image + recompiled function table
    //   0x90000000-0x9FFFFFFF  virtual, 4 KB pages (thread stacks, kernel objects)
    //   0xA0000000-0xBFFFFFFF  physical memory, 64 KB page view   \
    //   0xC0000000-0xDFFFFFFF  physical memory, 16 MB page view    > three views of the SAME 512 MB
    //   0xE0000000-0xFFFFFFFF  physical memory, 4 KB page view    /  (E0 view is offset by 4 KB)

    constexpr uint32_t kPhysicalSize = 0x20000000;

    // Backed by Xenia's xe::Memory (runtime/xenia_glue/memory_xe.cpp). Unlike the earlier
    // layout, only allocated pages are committed.
    bool MemoryInit();

    // Commits [base, base+size) in the XEX heap (image + recompiled function table).
    bool MapImage(uint32_t base, uint32_t size);

    // Host-side writes that bypass the CPU (e.g. ReadFile into guest memory) must not go through
    // the virtual view: xe::Memory write-protects physical pages the GPU has cached, and the OS
    // fails such I/O instead of raising the fault that would invalidate them. For physical
    // addresses this returns the unprotected raw physical view; call HostWriteDone afterwards so
    // the GPU invalidates its copies (Xenia's XFile::ReadInternal does the same).
    uint8_t* HostWritePointer(uint32_t guest);
    void HostWriteDone(uint32_t guest, uint32_t length);

    class GuestHeap
    {
    public:
        // Addresses handed out are in [begin, end); `hostOffset` is added when touching memory
        // (used by the physical heap, which allocates physical offsets).
        GuestHeap(const char* name, uint32_t begin, uint32_t end, uint32_t pageSize, uint32_t hostOffset = 0);

        // Returns 0 on failure (note: physical offset 0 is never handed out). `fixed` != 0 requests a specific address.
        uint32_t Alloc(uint32_t size, uint32_t alignment = 0, uint32_t fixed = 0, bool topDown = false);
        bool Free(uint32_t address);
        uint32_t QuerySize(uint32_t address) const; // size of the allocation containing address (0 if none)
        uint32_t QueryBase(uint32_t address) const;
        bool Contains(uint32_t address) const { return address >= m_begin && address < m_end; }
        uint32_t PageSize() const { return m_pageSize; }

    private:
        struct Impl;
        Impl* m;
        uint32_t m_begin, m_end, m_pageSize, m_hostOffset;
    };

    extern GuestHeap g_virtualHeap;   // 64K pages
    extern GuestHeap g_systemHeap;    // 4K pages: stacks, kernel structures
    extern GuestHeap g_physicalHeap;  // physical offsets [0x1000, 0x20000000)

    // Physical helpers
    inline bool IsPhysicalAddress(uint32_t a) { return a >= 0xA0000000; }
    inline uint32_t PhysicalOffset(uint32_t a) { return a & (kPhysicalSize - 1); }

    // Convenience for kernel-internal guest allocations (zeroed)
    uint32_t AllocSystem(uint32_t size, uint32_t alignment = 16);
    void FreeSystem(uint32_t address);
}
