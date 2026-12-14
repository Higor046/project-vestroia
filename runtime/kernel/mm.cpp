// Memory manager imports.
#include "../memory.h"

using namespace rt;

constexpr uint32_t MEM_COMMIT_ = 0x1000, MEM_RESERVE_ = 0x2000, MEM_DECOMMIT_ = 0x4000, MEM_RELEASE_ = 0x8000,
                   MEM_TOP_DOWN_ = 0x100000, MEM_LARGE_PAGES_ = 0x20000000, MEM_16MB_PAGES_ = 0x80000000;

static GuestHeap* VirtualHeapFor(uint32_t address)
{
    if (g_virtualHeap.Contains(address)) return &g_virtualHeap;
    if (g_systemHeap.Contains(address)) return &g_systemHeap;
    return nullptr;
}

// NtAllocateVirtualMemory(base_address*, region_size*, allocation_type, protect, unknown)
GUEST_IMPORT(NtAllocateVirtualMemory)
{
    uint32_t basePtr = ctx.r3.u32, sizePtr = ctx.r4.u32, type = ctx.r5.u32;
    uint32_t addr0 = r32(basePtr), size = r32(sizePtr);

    if (addr0)
    {
        // Committing into an existing reservation: memory is always committed, just report it.
        if (GuestHeap* heap = VirtualHeapFor(addr0))
        {
            if (heap->QueryBase(addr0))
            {
                uint32_t page = heap->PageSize();
                uint32_t start = addr0 & ~(page - 1);
                uint32_t end = (addr0 + size + page - 1) & ~(page - 1);
                w32(basePtr, start);
                w32(sizePtr, end - start);
                ctx.r3.u64 = STATUS_SUCCESS;
                return;
            }
        }
    }

    uint32_t addr = g_virtualHeap.Alloc(size, 0, addr0, (type & MEM_TOP_DOWN_) != 0);
    if (!addr)
    {
        LOGE("NtAllocateVirtualMemory(addr0=%08X, size=0x%X, type=%X) failed", addr0, size, type);
        ctx.r3.u64 = STATUS_NO_MEMORY;
        return;
    }
    w32(basePtr, addr);
    w32(sizePtr, g_virtualHeap.QuerySize(addr));
    LOGT("NtAllocateVirtualMemory(size=0x%X, type=%X) -> %08X", size, type, addr);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtFreeVirtualMemory(base_address*, region_size*, free_type, unknown)
GUEST_IMPORT(NtFreeVirtualMemory)
{
    uint32_t basePtr = ctx.r3.u32, sizePtr = ctx.r4.u32, type = ctx.r5.u32;
    uint32_t addr0 = r32(basePtr);
    GuestHeap* heap = VirtualHeapFor(addr0);
    if (!heap) { ctx.r3.u64 = STATUS_INVALID_PARAMETER; return; }
    if (type & MEM_RELEASE_)
    {
        uint32_t allocBase = heap->QueryBase(addr0);
        uint32_t size = heap->QuerySize(addr0);
        if (!allocBase || !heap->Free(allocBase)) { ctx.r3.u64 = STATUS_INVALID_PARAMETER; return; }
        w32(basePtr, allocBase);
        if (sizePtr) w32(sizePtr, size);
    }
    // MEM_DECOMMIT: memory stays committed; contents are left as-is.
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtQueryVirtualMemory(address, MEMORY_BASIC_INFORMATION* out, unknown)
GUEST_IMPORT(NtQueryVirtualMemory)
{
    uint32_t address = ctx.r3.u32, out = ctx.r4.u32;
    GuestHeap* heap = VirtualHeapFor(address);
    uint32_t addr0 = heap ? heap->QueryBase(address) : 0;
    uint32_t size = heap ? heap->QuerySize(address) : 0;
    uint32_t page = heap ? heap->PageSize() : 0x1000;
    w32(out + 0x00, address & ~(page - 1));          // BaseAddress
    w32(out + 0x04, addr0);                           // AllocationBase
    w32(out + 0x08, addr0 ? 4 : 0);                   // AllocationProtect (PAGE_READWRITE)
    w32(out + 0x0C, addr0 ? addr0 + size - (address & ~(page - 1)) : page); // RegionSize
    w32(out + 0x10, addr0 ? MEM_COMMIT_ : 0x10000);   // State (MEM_FREE)
    w32(out + 0x14, addr0 ? 4 : 1);                   // Protect
    w32(out + 0x18, addr0 ? 0x20000 : 0);             // Type (MEM_PRIVATE)
    ctx.r3.u64 = STATUS_SUCCESS;
}

// MmAllocatePhysicalMemoryEx(flags, size, protect, min_address, max_address, alignment) -> address
GUEST_IMPORT(MmAllocatePhysicalMemoryEx)
{
    uint32_t size = ctx.r4.u32, protect = ctx.r5.u32, maxAddr = ctx.r7.u32, alignment = ctx.r8.u32;
    // On hardware the 0xE0000000 (4 KB page) window is offset by +0x1000 from physical memory and
    // the title's D3D applies that offset when converting CPU->GPU addresses. Recompiled code
    // accesses guest memory directly, so that 4 KB shift cannot be mirrored; hand out 0xA0000000
    // addresses for 4 KB allocations instead (no offset there).
    uint32_t view = (protect & MEM_16MB_PAGES_) ? 0xC0000000 : 0xA0000000;
    uint32_t pageAlign = (protect & MEM_16MB_PAGES_) ? 0x1000000 : (protect & MEM_LARGE_PAGES_) ? 0x10000 : 0x1000;
    uint32_t align = std::max(alignment, pageAlign);

    uint32_t phys = g_physicalHeap.Alloc(size, align, 0, false);
    if (!phys || (maxAddr && phys + size - 1 > (maxAddr & (kPhysicalSize - 1)) && maxAddr < kPhysicalSize))
    {
        LOGE("MmAllocatePhysicalMemoryEx(size=0x%X, protect=%X, max=%08X) failed", size, protect, maxAddr);
        if (phys) g_physicalHeap.Free(phys);
        ctx.r3.u64 = 0;
        return;
    }
    LOGT("MmAllocatePhysicalMemoryEx(size=0x%X, protect=%X, align=0x%X) -> %08X", size, protect, alignment, view + phys);
    ctx.r3.u64 = view + phys;
}

// MmFreePhysicalMemory(type, address)
GUEST_IMPORT(MmFreePhysicalMemory)
{
    g_physicalHeap.Free(PhysicalOffset(ctx.r4.u32));
}

GUEST_IMPORT(MmGetPhysicalAddress)
{
    uint32_t a = ctx.r3.u32;
    ctx.r3.u64 = IsPhysicalAddress(a) ? PhysicalOffset(a) : a;
}

GUEST_IMPORT(MmQueryAllocationSize)
{
    uint32_t a = ctx.r3.u32;
    if (IsPhysicalAddress(a))
        ctx.r3.u64 = g_physicalHeap.QuerySize(PhysicalOffset(a));
    else if (GuestHeap* h = VirtualHeapFor(a))
        ctx.r3.u64 = h->QuerySize(a);
    else
        ctx.r3.u64 = 0;
}

GUEST_IMPORT(MmQueryAddressProtect)
{
    uint32_t a = ctx.r3.u32;
    // Physical memory is reported as write-combined/no-cache where the title asked for it; we
    // only track RW.
    ctx.r3.u64 = (IsPhysicalAddress(a) || VirtualHeapFor(a) || (a >= 0x82000000 && a < 0x84000000)) ? 4 : 0;
}

GUEST_IMPORT(MmSetAddressProtect) {}

// MmMapIoSpace(unknown, physical_address, size, protect) -> CPU address aliasing that memory
GUEST_IMPORT(MmMapIoSpace)
{
    uint32_t phys = ctx.r4.u32;
    ctx.r3.u64 = IsPhysicalAddress(phys) ? phys : 0xA0000000u + PhysicalOffset(phys);
}
