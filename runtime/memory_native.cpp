// Guest memory without Xenia (default build; BAKUGAN_WITH_XENIA=ON uses xenia_glue/memory_xe.cpp).
//
// One 4 GB host reservation (g_base) laid out like the Xbox 360 (see memory.h). The 512 MB of
// physical memory is a single pagefile-backed section mapped at the three physical views
// (A0000000, C0000000, E0000000; no E0 +4 KB adjustment, as the recompiled code accesses
// base + address) and its first 16 MB also at 7F000000 (GPU writeback/MMIO window: the GPU
// registers at 7FC80000 alias physical 00C80000). The other ranges are plain reservations whose
// pages are committed by the heaps. Built with placeholders (VirtualAlloc2/MapViewOfFile3), so
// the views land exactly inside the reservation.
//
// No write watches: the native renderer detects CPU changes by hashing, so HostWritePointer is the
// plain view and HostWriteDone has nothing to do.
#include "memory.h"

#include <algorithm>
#include <map>
#include <mutex>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#pragma comment(lib, "onecore.lib")

namespace rt
{
    uint8_t* g_base = nullptr;

    namespace
    {
        constexpr uint64_t kGuestSpace = 0x100000000ull;
        constexpr uint32_t kPhysicalReserved = 0x01000000; // physical 0-16 MB: GPU writeback window (7F000000)

        // Ranges of the 4 GB space, in order. section: offset/size of the physical section mapped there.
        struct Range { uint64_t begin, end; bool view; uint64_t sectionSize; };
        const Range kRanges[] = {
            { 0x00000000, 0x7F000000, false, 0 },
            { 0x7F000000, 0x80000000, true, kPhysicalReserved },
            { 0x80000000, 0xA0000000, false, 0 },
            { 0xA0000000, 0xC0000000, true, kPhysicalSize },
            { 0xC0000000, 0xE0000000, true, kPhysicalSize },
            { 0xE0000000, 0x100000000ull, true, kPhysicalSize },
        };
    }

    bool MemoryInit()
    {
        HANDLE section = CreateFileMapping2(INVALID_HANDLE_VALUE, nullptr, FILE_MAP_READ | FILE_MAP_WRITE, PAGE_READWRITE,
                                            SEC_COMMIT, kPhysicalSize, nullptr, nullptr, 0);
        if (!section)
        {
            LOGE("guest memory: physical section (%u MB) failed: %lu", kPhysicalSize >> 20, GetLastError());
            return false;
        }
        // Several attempts: another thread could take the address range between steps.
        for (int attempt = 0; attempt < 8 && !g_base; attempt++)
        {
            auto* base = static_cast<uint8_t*>(VirtualAlloc2(GetCurrentProcess(), nullptr, kGuestSpace,
                                                             MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
            if (!base)
            {
                LOGE("guest memory: 4 GB reservation failed: %lu", GetLastError());
                return false;
            }
            bool ok = true;
            // Split the placeholder into one placeholder per range (the last one is the remainder).
            for (size_t i = 0; ok && i + 1 < std::size(kRanges); i++)
                ok = VirtualFree(base + kRanges[i].begin, SIZE_T(kRanges[i].end - kRanges[i].begin),
                                 MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0;
            for (size_t i = 0; ok && i < std::size(kRanges); i++)
            {
                const Range& r = kRanges[i];
                SIZE_T size = SIZE_T(r.end - r.begin);
                if (r.view)
                    ok = MapViewOfFile3(section, GetCurrentProcess(), base + r.begin, 0, size, MEM_REPLACE_PLACEHOLDER,
                                        PAGE_READWRITE, nullptr, 0) != nullptr;
                else
                    ok = VirtualAlloc2(GetCurrentProcess(), base + r.begin, size, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                                       PAGE_NOACCESS, nullptr, 0) != nullptr;
            }
            if (!ok)
            {
                LOGW("guest memory: layout attempt %d failed (%lu), retrying", attempt, GetLastError());
                for (const Range& r : kRanges) // best effort cleanup of whatever was created
                {
                    if (r.view)
                        UnmapViewOfFile2(GetCurrentProcess(), base + r.begin, 0);
                    VirtualFree(base + r.begin, 0, MEM_RELEASE);
                }
                continue;
            }
            g_base = base;
        }
        CloseHandle(section); // the views keep the section alive
        if (!g_base)
        {
            LOGE("guest memory: could not build the 4 GB layout");
            return false;
        }
        LOGI("Guest memory (native) at host %p, physical section %u MB", g_base, kPhysicalSize >> 20);
        return true;
    }

    // First-fit page allocator over [begin, end) of the guest space (+ hostOffset for physical).
    struct GuestHeap::Impl
    {
        std::mutex mutex;
        std::map<uint32_t, uint32_t> blocks; // heap address -> size (both page aligned)
        uint32_t lowest = 0;                 // first address handed out (physical: above the GPU window)
        bool physical = false;

        bool Overlaps(uint32_t a, uint32_t size) const
        {
            auto it = blocks.upper_bound(a);
            if (it != blocks.end() && it->first < a + size)
                return true;
            if (it != blocks.begin())
            {
                --it;
                if (uint64_t(it->first) + it->second > a)
                    return true;
            }
            return false;
        }
    };

    GuestHeap::GuestHeap(const char*, uint32_t begin, uint32_t end, uint32_t pageSize, uint32_t hostOffset)
        : m(new Impl), m_begin(begin), m_end(end), m_pageSize(pageSize), m_hostOffset(hostOffset)
    {
        m->physical = hostOffset != 0;
        m->lowest = m->physical ? std::max(begin, kPhysicalReserved) : begin;
    }

    static bool CommitPages(uint32_t guest, uint32_t size)
    {
        return VirtualAlloc(g_base + guest, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
    }

    uint32_t GuestHeap::Alloc(uint32_t size, uint32_t alignment, uint32_t fixed, bool topDown)
    {
        if (size == 0)
            return 0;
        alignment = std::max(alignment, m_pageSize);
        size = (size + m_pageSize - 1) & ~(m_pageSize - 1);
        std::lock_guard lock(m->mutex);
        uint32_t address = 0;
        if (fixed)
        {
            uint32_t a = fixed & ~(m_pageSize - 1);
            if (a < m->lowest || uint64_t(a) + size > m_end || m->Overlaps(a, size))
                return 0;
            address = a;
        }
        else if (!topDown)
        {
            uint32_t a = (m->lowest + alignment - 1) & ~(alignment - 1);
            for (auto it = m->blocks.lower_bound(m->lowest);; ++it)
            {
                uint64_t gapEnd = it == m->blocks.end() ? m_end : it->first;
                if (uint64_t(a) + size <= gapEnd)
                {
                    address = a;
                    break;
                }
                if (it == m->blocks.end())
                    return 0;
                uint64_t next = (uint64_t(it->first) + it->second + alignment - 1) & ~uint64_t(alignment - 1);
                if (next >= m_end)
                    return 0;
                a = uint32_t(next);
            }
        }
        else
        {
            uint64_t gapEnd = m_end;
            auto it = m->blocks.end();
            for (;;)
            {
                uint64_t gapBegin = m->lowest;
                if (it != m->blocks.begin())
                    gapBegin = std::max<uint64_t>(gapBegin, uint64_t(std::prev(it)->first) + std::prev(it)->second);
                if (gapEnd >= size)
                {
                    uint64_t a = (gapEnd - size) & ~uint64_t(alignment - 1);
                    if (a >= gapBegin)
                    {
                        address = uint32_t(a);
                        break;
                    }
                }
                if (it == m->blocks.begin())
                    return 0;
                --it;
                gapEnd = it->first;
            }
        }
        uint32_t guest = address + m_hostOffset;
        if (!m->physical && !CommitPages(guest, size))
            return 0;
        m->blocks[address] = size;
        memset(g_base + guest, 0, size);
        return address;
    }

    bool GuestHeap::Free(uint32_t address)
    {
        std::lock_guard lock(m->mutex);
        auto it = m->blocks.find(address);
        if (it == m->blocks.end())
            return false;
        if (!m->physical)
            VirtualFree(g_base + address + m_hostOffset, it->second, MEM_DECOMMIT);
        m->blocks.erase(it);
        return true;
    }

    uint32_t GuestHeap::QueryBase(uint32_t address) const
    {
        std::lock_guard lock(m->mutex);
        auto it = m->blocks.upper_bound(address);
        if (it == m->blocks.begin())
            return 0;
        --it;
        return address < uint64_t(it->first) + it->second ? it->first : 0;
    }

    uint32_t GuestHeap::QuerySize(uint32_t address) const
    {
        std::lock_guard lock(m->mutex);
        auto it = m->blocks.upper_bound(address);
        if (it == m->blocks.begin())
            return 0;
        --it;
        return address < uint64_t(it->first) + it->second ? it->second : 0;
    }

    GuestHeap g_virtualHeap("virtual", 0x40000000, 0x7F000000, 0x10000);
    GuestHeap g_systemHeap("system", 0x90000000, 0xA0000000, 0x1000);
    GuestHeap g_physicalHeap("physical", 0x00000000, kPhysicalSize, 0x10000, 0xA0000000);

    uint8_t* HostWritePointer(uint32_t guest)
    {
        if (guest >= 0xA0000000u) // A0/C0/E0 views of the same memory: use A0
            return g_base + 0xA0000000u + (guest & 0x1FFFFFFFu);
        return g_base + guest;
    }

    void HostWriteDone(uint32_t, uint32_t) {}

    bool MapImage(uint32_t base, uint32_t size)
    {
        size = (size + 0xFFFF) & ~0xFFFFu;
        return CommitPages(base, size);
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
