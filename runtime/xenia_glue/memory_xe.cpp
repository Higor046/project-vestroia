// Guest memory backed by Xenia's xe::Memory (replaces the former placeholder-based layout).
//
// Xenia's Memory owns the 4 GB guest view (+512 MB physical), the heaps and the access-violation
// based write watches that its GPU module uses to invalidate cached textures/buffers. The
// runtime's GuestHeap API is kept and forwarded to the matching Xenia heap:
//   g_virtualHeap  -> 0x40000000 heap (64 KB pages)
//   g_systemHeap   -> 0x90000000 heap (4 KB pages)
//   g_physicalHeap -> 0xA0000000 physical heap (64 KB pages); returns *physical offsets*
// Notes:
//  * The recompiled code accesses guest memory as base + address (no 0xE0000000 +4 KB
//    adjustment), so physical allocations are only ever handed out through the A0000000 view.
//  * GPU registers (0x7FC80000) are accessed by the title as plain memory and polled by the
//    runtime (kernel/video.cpp); that window aliases physical 0x00C80000, which is reserved here
//    so no allocation ever overlaps it.
#include "../memory.h"
#include "xe_glue.h"

#include "xenia/memory.h"

#include <algorithm>
#include <memory>
#include <mutex>

namespace rt
{
    uint8_t* g_base = nullptr;

    static std::unique_ptr<xe::Memory> s_memory;

    xe::Memory* XeMemory() { return s_memory.get(); }

    bool MemoryInit()
    {
        s_memory = std::make_unique<xe::Memory>();
        if (!s_memory->Initialize())
        {
            LOGE("xe::Memory initialization failed");
            return false;
        }
        g_base = s_memory->virtual_membase();
        // (Physical 0-16 MB, which the 0x7F000000 window incl. the GPU registers aliases, is
        // already reserved by xe::Memory for "GPU writeback & XPS".)

        LOGI("Guest memory (xe::Memory) at host %p, physical at %p", g_base, s_memory->physical_membase());
        return true;
    }

    struct GuestHeap::Impl
    {
        uint32_t lookupAddress;
        bool physical;
        xe::BaseHeap* heap = nullptr;

        xe::BaseHeap* Get()
        {
            if (!heap)
                heap = const_cast<xe::BaseHeap*>(s_memory->LookupHeap(lookupAddress));
            return heap;
        }
    };

    GuestHeap::GuestHeap(const char*, uint32_t begin, uint32_t end, uint32_t pageSize, uint32_t hostOffset)
        : m(new Impl{ begin + hostOffset, hostOffset != 0 }), m_begin(begin), m_end(end), m_pageSize(pageSize),
          m_hostOffset(hostOffset)
    {
    }

    uint32_t GuestHeap::Alloc(uint32_t size, uint32_t alignment, uint32_t fixed, bool topDown)
    {
        if (size == 0)
            return 0;
        xe::BaseHeap* heap = m->Get();
        uint32_t page = heap->page_size();
        alignment = std::max(alignment, page);
        size = (size + page - 1) & ~(page - 1);
        const uint32_t type = xe::kMemoryAllocationReserve | xe::kMemoryAllocationCommit;
        const uint32_t protect = xe::kMemoryProtectRead | xe::kMemoryProtectWrite;

        uint32_t address = 0;
        if (fixed)
        {
            uint32_t a = (fixed + m_hostOffset) & ~(page - 1);
            if (!heap->AllocFixed(a, size, alignment, type, protect))
                return 0;
            address = a;
        }
        else if (!heap->Alloc(size, alignment, type, protect, topDown, &address))
        {
            return 0;
        }
        memset(g_base + address, 0, size);
        return address - m_hostOffset;
    }

    bool GuestHeap::Free(uint32_t address)
    {
        return m->Get()->Release(address + m_hostOffset);
    }

    uint32_t GuestHeap::QueryBase(uint32_t address) const
    {
        xe::HeapAllocationInfo info{};
        if (!m->Get()->QueryRegionInfo(address + m_hostOffset, &info) || !info.state)
            return 0;
        return info.allocation_base - m_hostOffset;
    }

    uint32_t GuestHeap::QuerySize(uint32_t address) const
    {
        xe::HeapAllocationInfo info{};
        if (!m->Get()->QueryRegionInfo(address + m_hostOffset, &info) || !info.state)
            return 0;
        return info.allocation_size;
    }

    GuestHeap g_virtualHeap("virtual", 0x40000000, 0x7F000000, 0x10000);
    GuestHeap g_systemHeap("system", 0x90000000, 0xA0000000, 0x1000);
    GuestHeap g_physicalHeap("physical", 0x00000000, kPhysicalSize, 0x10000, 0xA0000000);

    static bool IsPhysicalView(uint32_t guest) { return guest >= 0xA0000000u; }

    uint8_t* HostWritePointer(uint32_t guest)
    {
        // Same mapping the recompiled code uses for A0/C0/E0 (no E0 +4 KB adjustment).
        if (IsPhysicalView(guest))
            return s_memory->physical_membase() + (guest & 0x1FFFFFFFu);
        return g_base + guest;
    }

    void HostWriteDone(uint32_t guest, uint32_t length)
    {
        if (!length || !IsPhysicalView(guest))
            return;
        auto* heap = const_cast<xe::BaseHeap*>(s_memory->LookupHeap(guest));
        if (heap && heap->heap_type() == xe::HeapType::kGuestPhysical)
            static_cast<xe::PhysicalHeap*>(heap)->TriggerCallbacks(xe::global_critical_region::AcquireDirect(), guest,
                                                                  length, true, true);
    }

    bool MapImage(uint32_t base, uint32_t size)
    {
        auto* heap = const_cast<xe::BaseHeap*>(s_memory->LookupHeap(base));
        size = (size + 0xFFFF) & ~0xFFFFu;
        return heap->AllocFixed(base, size, 0x10000, xe::kMemoryAllocationReserve | xe::kMemoryAllocationCommit,
                                xe::kMemoryProtectRead | xe::kMemoryProtectWrite);
    }

    // Small kernel structures: bump-allocate from 64 KB system chunks (never freed individually).
    static std::mutex s_smallMutex;
    static uint32_t s_smallCursor = 0, s_smallEnd = 0;

    uint32_t AllocSystem(uint32_t size, uint32_t alignment)
    {
        if (size >= 0x1000)
            return g_systemHeap.Alloc(size, std::max<uint32_t>(alignment, 0x1000));

        std::lock_guard lock(s_smallMutex);
        uint32_t align = std::max<uint32_t>(alignment, 16);
        uint32_t a = (s_smallCursor + align - 1) & ~(align - 1);
        if (!s_smallCursor || a + size > s_smallEnd)
        {
            s_smallCursor = g_systemHeap.Alloc(0x10000);
            s_smallEnd = s_smallCursor + 0x10000;
            a = s_smallCursor;
        }
        s_smallCursor = a + size;
        memset(g_base + a, 0, size);
        return a;
    }

    void FreeSystem(uint32_t address)
    {
        g_systemHeap.Free(address); // no-op for small (bump) allocations
    }
}
