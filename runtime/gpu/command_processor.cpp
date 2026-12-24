// Native Xenos command processor: executes the title's PM4 ring buffer. Packet semantics follow
// Xenia's CommandProcessor (src/xenia/gpu/pm4_command_processor_implement.h, BSD license): register
// writes, constants, fences (EVENT_WRITE_SHD, MEM_WRITE, COND_WRITE, scratch writeback), waits,
// interrupts, indirect buffers, occlusion query reports (faked) and the VdSwap packet.
// Drawing is not implemented yet: draw/resolve packets are only counted.
#include "gpu.h"
#include "shader_registry.h"
#include "shader_compiler.h"
#include "raw_shaders.h"
#include "renderer.h"
#include "../common.h"
#include "../memory.h"
#include "../kernel/thread.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#include <mutex>
#include <unordered_set>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace rt
{
    void GpuDispatchInterrupt(uint32_t callback, uint32_t userData, uint32_t source, uint32_t cpu);
    void GpuMirrorRegisters(const uint32_t* registers, uint32_t count);
}

namespace rt::gpu
{
    namespace
    {
        // Register indices (xenia/gpu/register_table.inc)
        constexpr uint32_t kRegisterCount = 0x5003;
        constexpr uint32_t REG_SCRATCH_UMSK = 0x01DC;
        constexpr uint32_t REG_SCRATCH_ADDR = 0x01DD;
        constexpr uint32_t REG_SCRATCH_REG0 = 0x0578;
        constexpr uint32_t REG_WRITEBACK_START = 0x0A04;
        constexpr uint32_t REG_WRITEBACK_SIZE = 0x0A05;
        constexpr uint32_t REG_COHER_STATUS_HOST = 0x0A31;
        constexpr uint32_t REG_D1MODE_V_COUNTER = 0x194C;
        constexpr uint32_t REG_VGT_EVENT_INITIATOR = 0x21F9;
        constexpr uint32_t REG_RB_SAMPLE_COUNT_ADDR = 0x2325;

        // PM4 type-3 opcodes (xenia/gpu/xenos.h)
        enum : uint32_t
        {
            PM4_ME_INIT = 0x48,
            PM4_NOP = 0x10,
            PM4_INDIRECT_BUFFER = 0x3F,
            PM4_INDIRECT_BUFFER_PFD = 0x37,
            PM4_WAIT_FOR_IDLE = 0x26,
            PM4_WAIT_REG_MEM = 0x3C,
            PM4_WAIT_REG_EQ = 0x52,
            PM4_WAIT_REG_GTE = 0x53,
            PM4_WAIT_UNTIL_READ = 0x5C,
            PM4_WAIT_IB_PFD_COMPLETE = 0x5D,
            PM4_REG_RMW = 0x21,
            PM4_REG_TO_MEM = 0x3E,
            PM4_MEM_WRITE = 0x3D,
            PM4_MEM_WRITE_CNTR = 0x4F,
            PM4_COND_EXEC = 0x44,
            PM4_COND_WRITE = 0x45,
            PM4_EVENT_WRITE = 0x46,
            PM4_EVENT_WRITE_SHD = 0x58,
            PM4_EVENT_WRITE_CFL = 0x59,
            PM4_EVENT_WRITE_EXT = 0x5A,
            PM4_EVENT_WRITE_ZPD = 0x5B,
            PM4_DRAW_INDX = 0x22,
            PM4_DRAW_INDX_2 = 0x36,
            PM4_DRAW_INDX_BIN = 0x34,
            PM4_DRAW_INDX_2_BIN = 0x35,
            PM4_VIZ_QUERY = 0x23,
            PM4_SET_STATE = 0x25,
            PM4_SET_CONSTANT = 0x2D,
            PM4_SET_CONSTANT2 = 0x55,
            PM4_SET_SHADER_CONSTANTS = 0x56,
            PM4_LOAD_ALU_CONSTANT = 0x2F,
            PM4_IM_LOAD = 0x27,
            PM4_IM_LOAD_IMMEDIATE = 0x2B,
            PM4_LOAD_CONSTANT_CONTEXT = 0x2E,
            PM4_INVALIDATE_STATE = 0x3B,
            PM4_SET_SHADER_BASES = 0x4A,
            PM4_SET_BIN_BASE_OFFSET = 0x4B,
            PM4_SET_BIN_MASK = 0x50,
            PM4_SET_BIN_SELECT = 0x51,
            PM4_CONTEXT_UPDATE = 0x5E,
            PM4_INTERRUPT = 0x54,
            PM4_XE_SWAP = 0x64,
            PM4_SET_BIN_MASK_LO = 0x60,
            PM4_SET_BIN_MASK_HI = 0x61,
            PM4_SET_BIN_SELECT_LO = 0x62,
            PM4_SET_BIN_SELECT_HI = 0x63,
        };

        uint32_t s_regs[kRegisterCount];
        uint32_t s_ringBase = 0, s_ringSizeDwords = 0;
        uint32_t s_readIndex = 0;
        uint32_t s_rptrWriteback = 0;
        std::atomic<uint32_t> s_writeIndex{ 0xBAADF00D };
        HANDLE s_writeEvent = nullptr;
        std::atomic<uint32_t> s_interruptCallback{ 0 }, s_interruptData{ 0 };
        std::atomic<uint32_t> s_counter{ 0 }; // vblank counter (EVENT_WRITE_SHD "write counter")
        std::atomic<uint64_t> s_idleTicks{ 0 }; // QPC ticks spent waiting for the game (detail::CommandProcessorIdleTicks)
        int64_t QpcNow() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
        uint64_t s_binMask = ~0ull, s_binSelect = ~0ull;
        uint32_t s_fakeZpd = 0;
        // Statistics
        std::atomic<uint64_t> s_draws{ 0 }, s_swaps{ 0 }, s_resolves{ 0 };
        std::atomic<uint64_t> s_drawsKnown{ 0 }, s_drawsVsOnly{ 0 }, s_drawsPsOnly{ 0 };
        std::atomic<uint64_t> s_compiledOk{ 0 }, s_compiledFailed{ 0 };

        // Currently loaded shaders (IM_LOAD). Immediate (inline) shaders are D3D/engine internal
        // microcode without a container.
        struct LoadedShader
        {
            uint32_t address = 0;   // physical, 0 = immediate
            uint32_t dwords = 0;
            uint64_t immediateHash = 0;
            bool known = false;
            ShaderInfo info{};
        };
        LoadedShader s_vs, s_ps;
        render::ShaderSource s_vsSource, s_psSource;
        bool s_render = [] { const char* v = getenv("BAKUGAN_NATIVE_DRAW"); return !v || strcmp(v, "0") != 0; }();

        void NoteUnknownShader(const LoadedShader& s, bool pixel)
        {
            static std::mutex m;
            static std::unordered_set<uint64_t> seen;
            uint64_t key = s.address ? s.address : s.immediateHash;
            std::lock_guard lock(m);
            if (seen.insert(key ^ (pixel ? 1ull << 63 : 0)).second)
                LOGI("[gpu] unknown %s shader: %s %08llX (%u dwords)", pixel ? "pixel" : "vertex",
                     s.address ? "address" : "immediate hash", (unsigned long long)key, s.dwords);
        }

        void LoadShader(bool pixel, uint32_t address, uint32_t dwords, const uint32_t* immediate)
        {
            LoadedShader& s = pixel ? s_ps : s_vs;
            s = {};
            s.address = address;
            s.dwords = dwords;
            if (address)
                s.known = LookupShader(address, s.info);
            else
            {
                uint64_t h = 0xCBF29CE484222325ull;
                for (uint32_t i = 0; i < dwords; i++)
                    h = (h ^ immediate[i]) * 0x100000001B3ull;
                s.immediateHash = h;
                if (!pixel)
                    s.known = MatchImmediateVertexShader(immediate, dwords, h, s.info);
            }
            if (!s.known)
                NoteUnknownShader(s, pixel);

            render::ShaderSource& src = pixel ? s_psSource : s_vsSource;
            src = {};
            src.valid = dwords != 0;
            src.container = s.known;
            src.containerHash = s.known ? s.info.hash : 0;
            src.containerAddress = s.known ? s.info.container : 0;
            src.code.resize(dwords);
            if (address)
            {
                const uint8_t* code = detail::Physical(address);
                for (uint32_t i = 0; i < dwords; i++)
                {
                    uint32_t v;
                    memcpy(&v, code + 4 * i, 4);
                    src.code[i] = __builtin_bswap32(v);
                }
                uint64_t h = 0xCBF29CE484222325ull;
                for (uint32_t v : src.code)
                    h = (h ^ v) * 0x100000001B3ull;
                src.codeHash = h;
            }
            else
            {
                memcpy(src.code.data(), immediate, size_t(dwords) * 4);
                src.codeHash = s.immediateHash;
            }
        }

        uint32_t GpuSwap(uint32_t v, uint32_t endian)
        {
            switch (endian & 3)
            {
            case 1: return ((v << 8) & 0xFF00FF00) | ((v >> 8) & 0x00FF00FF); // 8in16
            case 2: return __builtin_bswap32(v);                               // 8in32
            case 3: return (v >> 16) | (v << 16);                              // 16in32
            default: return v;
            }
        }

        // Stores a value the way the GPU does: endian-swapped, then written as a host dword.
        void StorePhysical(uint32_t address, uint32_t value)
        {
            uint32_t swapped = GpuSwap(value, address & 3);
            memcpy(detail::Physical(address & ~3u), &swapped, 4);
        }

        uint32_t LoadPhysical(uint32_t address)
        {
            uint32_t v;
            memcpy(&v, detail::Physical(address & ~3u), 4);
            return GpuSwap(v, address & 3);
        }

        // Ring/indirect buffer reader (dwords, big-endian in memory, wraps at capacity).
        struct Reader
        {
            const uint8_t* base;
            uint32_t capacity; // dwords
            uint32_t read;     // dword index
            uint32_t write;    // dword index
            uint32_t Count() const { return write >= read ? write - read : capacity - read + write; }
            uint32_t Next()
            {
                uint32_t v;
                memcpy(&v, base + 4 * read, 4);
                read = (read + 1) % capacity;
                return __builtin_bswap32(v);
            }
            void Skip(uint32_t n) { read = (read + n) % capacity; }
        };

        void WriteRegister(uint32_t index, uint32_t value)
        {
            if (index >= kRegisterCount)
                return;
            s_regs[index] = value;
            if (index - REG_SCRATCH_REG0 < 8)
            {
                uint32_t n = index - REG_SCRATCH_REG0;
                if ((1u << n) & s_regs[REG_SCRATCH_UMSK])
                {
                    // Big-endian store (Xenia: store_and_swap), unlike the endian-coded writes.
                    uint32_t be = __builtin_bswap32(value);
                    memcpy(detail::Physical((s_regs[REG_SCRATCH_ADDR] + n * 4) & ~3u), &be, 4);
                }
            }
            else if (index == REG_COHER_STATUS_HOST)
            {
                s_regs[index] |= 0x80000000u;
            }
        }

        void Interrupt(uint32_t source, uint32_t cpu)
        {
            uint32_t callback = s_interruptCallback.load();
            if (!callback)
                return;
            GpuMirrorRegisters(s_regs, kRegisterCount);
            GpuDispatchInterrupt(callback, s_interruptData.load(), source, cpu);
        }

        bool MatchValueAndRef(uint32_t value, uint32_t ref, uint32_t waitInfo)
        {
            return ((((value < ref) << 1) | ((value <= ref) << 2) | ((value == ref) << 3) |
                     ((value != ref) << 4) | ((value >= ref) << 5) | ((value > ref) << 6) | (1 << 7)) >>
                    (waitInfo & 7)) & 1;
        }

        void ExecuteBuffer(Reader& r);

        // Diagnostics: BAKUGAN_GPU_PACKET_LOG=<n> logs the first n packets.
        uint32_t s_packetLogLeft = [] { const char* v = getenv("BAKUGAN_GPU_PACKET_LOG"); return v ? uint32_t(atoi(v)) : 0u; }();

        bool ExecutePacket(Reader& r)
        {
            if (s_packetLogLeft && r.Count() && __builtin_bswap32(*reinterpret_cast<const uint32_t*>(r.base + 4 * r.read)) != 0)
            {
                s_packetLogLeft--;
                char text[200];
                int n = snprintf(text, sizeof(text), "[gpu] pkt @%u:", r.read);
                Reader peek = r;
                uint32_t first = peek.Next();
                uint32_t words = (first >> 30) == 3 ? ((first >> 16) & 0x3FFF) + 2 : (first >> 30) == 0 ? ((first >> 16) & 0x3FFF) + 2 : 1;
                n += snprintf(text + n, sizeof(text) - n, " %08X", first);
                for (uint32_t i = 1; i < std::min<uint32_t>(words, 8) && peek.Count(); i++)
                    n += snprintf(text + n, sizeof(text) - n, " %08X", peek.Next());
                LOGI("%s", text);
            }
            uint32_t packet = r.Next();
            if (packet == 0 || packet == 0x0BADF00D)
                return true;
            uint32_t type = packet >> 30;
            if (type == 0)
            {
                uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
                if (r.Count() < count)
                    return false;
                uint32_t baseIndex = packet & 0x7FFF;
                bool one = (packet >> 15) & 1;
                for (uint32_t i = 0; i < count; i++)
                    WriteRegister(one ? baseIndex : baseIndex + i, r.Next());
                return true;
            }
            if (type == 1)
            {
                uint32_t a = r.Next(), b = r.Next();
                WriteRegister(packet & 0x7FF, a);
                WriteRegister((packet >> 11) & 0x7FF, b);
                return true;
            }
            if (type == 2)
                return true;

            uint32_t opcode = (packet >> 8) & 0x7F;
            uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
            if (r.Count() < count)
                return false;
            uint32_t end = (r.read + count) % r.capacity;
            if ((packet & 1) && (!(s_binSelect & s_binMask) || opcode == PM4_XE_SWAP))
            {
                r.Skip(count);
                return true;
            }
            switch (opcode)
            {
            case PM4_INTERRUPT:
            {
                uint32_t mask = r.Next();
                for (uint32_t n = 0; n < 6; n++)
                    if (mask & (1u << n))
                        Interrupt(1, n);
                break;
            }
            case PM4_XE_SWAP:
            {
                r.Next(); // 'SWAP'
                uint32_t front = r.Next(), width = r.Next(), height = r.Next();
                s_swaps++;
                if (!s_render || !render::Swap(front, width, height))
                    detail::Present(front, width, height);
                s_counter++;
                break;
            }
            case PM4_INDIRECT_BUFFER:
            case PM4_INDIRECT_BUFFER_PFD:
            {
                uint32_t ptr = r.Next();
                uint32_t length = r.Next() & 0xFFFFF;
                if (length)
                {
                    Reader sub{ detail::Physical(ptr), length, 0, 0 };
                    sub.capacity = length + 1; // linear: never wraps
                    sub.write = length;
                    ExecuteBuffer(sub);
                }
                break;
            }
            case PM4_WAIT_REG_MEM:
            {
                uint32_t waitInfo = r.Next(), poll = r.Next(), ref = r.Next(), mask = r.Next(), wait = r.Next();
                bool memory = (waitInfo & 0x10) != 0;
                auto waitStart = std::chrono::steady_clock::now();
                int64_t idleStart = QpcNow();
                bool reported = false;
                for (;;)
                {
                    if (!reported && std::chrono::steady_clock::now() - waitStart > std::chrono::seconds(2))
                    {
                        reported = true;
                        LOGW("[gpu] WAIT_REG_MEM stuck: info=%08X %s %08X ref=%08X mask=%08X current=%08X",
                             waitInfo, memory ? "mem" : "reg", poll, ref, mask,
                             memory ? LoadPhysical(poll) : (poll < kRegisterCount ? s_regs[poll] : 0));
                    }
                    uint32_t value;
                    if (memory)
                        value = LoadPhysical(poll);
                    else
                    {
                        if (poll == REG_COHER_STATUS_HOST)
                            s_regs[REG_COHER_STATUS_HOST] = 0; // everything is coherent
                        value = poll < kRegisterCount ? s_regs[poll] : 0;
                    }
                    if (MatchValueAndRef(value & mask, ref, waitInfo))
                    {
                        s_idleTicks += uint64_t(QpcNow() - idleStart);
                        break;
                    }
                    if (wait >= 0x100)
                        Sleep(wait / 0x100);
                    else
                        std::this_thread::yield();
                }
                break;
            }
            case PM4_REG_RMW:
            {
                uint32_t info = r.Next(), andMask = r.Next(), orMask = r.Next();
                uint32_t value = s_regs[info & 0x1FFF];
                value &= (info >> 31) ? s_regs[andMask & 0x1FFF] : andMask;
                value |= ((info >> 30) & 1) ? s_regs[orMask & 0x1FFF] : orMask;
                WriteRegister(info & 0x1FFF, value);
                break;
            }
            case PM4_REG_TO_MEM:
            {
                uint32_t reg = r.Next(), mem = r.Next();
                StorePhysical(mem, reg < kRegisterCount ? s_regs[reg] : 0);
                break;
            }
            case PM4_MEM_WRITE:
            {
                uint32_t address = r.Next();
                for (uint32_t i = 0; i + 1 < count; i++, address += 4)
                    StorePhysical(address, r.Next());
                break;
            }
            case PM4_COND_WRITE:
            {
                uint32_t waitInfo = r.Next(), poll = r.Next(), ref = r.Next(), mask = r.Next();
                uint32_t writeAddress = r.Next(), data = r.Next();
                uint32_t value = (waitInfo & 0x10) ? LoadPhysical(poll) : (poll < kRegisterCount ? s_regs[poll] : 0);
                if (MatchValueAndRef(value & mask, ref, waitInfo))
                {
                    if (waitInfo & 0x100)
                        StorePhysical(writeAddress, data);
                    else
                        WriteRegister(writeAddress, data);
                }
                break;
            }
            case PM4_EVENT_WRITE:
                s_regs[REG_VGT_EVENT_INITIATOR] = r.Next() & 0x3F;
                break;
            case PM4_EVENT_WRITE_SHD:
            {
                uint32_t initiator = r.Next(), address = r.Next(), value = r.Next();
                s_regs[REG_VGT_EVENT_INITIATOR] = initiator & 0x3F;
                uint32_t data = (initiator >> 31) ? s_counter.load() : value;
                uint32_t swapped = GpuSwap(data, address & 3);
                address &= ~3u;
                uint8_t* dest = detail::Physical(address);
                if (address > 0x1FFFFFFF)
                {
                    uint32_t wbBase = s_regs[REG_WRITEBACK_START], wbSize = s_regs[REG_WRITEBACK_SIZE];
                    uint32_t offset = address - wbBase;
                    if (wbBase && offset < wbSize)
                        dest = g2h<uint8_t>(0x7F000000 + offset);
                }
                memcpy(dest, &swapped, 4);
                break;
            }
            case PM4_EVENT_WRITE_EXT:
            {
                uint32_t initiator = r.Next(), address = r.Next();
                s_regs[REG_VGT_EVENT_INITIATOR] = initiator & 0x3F;
                // Screen extents of the previous draws: report "everything" (8192 >> 3).
                uint16_t extents[6] = { 0, uint16_t(8192 >> 3), 0, uint16_t(8192 >> 3), 0, 1 };
                uint16_t* dest = reinterpret_cast<uint16_t*>(detail::Physical(address & ~3u));
                for (int i = 0; i < 6; i++)
                    dest[i] = __builtin_bswap16(extents[i]);
                break;
            }
            case PM4_EVENT_WRITE_ZPD:
            {
                uint32_t initiator = r.Next();
                s_regs[REG_VGT_EVENT_INITIATOR] = initiator & 0x3F;
                uint32_t report = s_regs[REG_RB_SAMPLE_COUNT_ADDR];
                if (report)
                {
                    // Fake occlusion results (Xenia's fake mode): a decreasing sample count.
                    s_fakeZpd = s_fakeZpd <= 80 ? 100 : s_fakeZpd - 1;
                    uint32_t counts[8] = {};
                    counts[0] = s_fakeZpd - (s_fakeZpd >> 1); counts[1] = s_fakeZpd >> 1; // total
                    counts[4] = counts[0]; counts[5] = counts[1];                       // zpass
                    memcpy(detail::Physical(report), counts, sizeof(counts));          // little endian
                }
                break;
            }
            case PM4_DRAW_INDX:
            case PM4_DRAW_INDX_2:
            {
                s_draws++;
                if (s_vs.known && s_ps.known) s_drawsKnown++;
                else if (s_vs.known) s_drawsVsOnly++;
                else if (s_ps.known) s_drawsPsOnly++;
                uint32_t remaining = count;
                if (opcode == PM4_DRAW_INDX && remaining)
                {
                    r.Next(); // viz query token
                    remaining--;
                }
                uint32_t initiator = remaining ? (remaining--, r.Next()) : 0;
                uint32_t indexBase = 0, indexSize = 0;
                if (((initiator >> 6) & 3) == 0 && remaining >= 2)
                {
                    indexBase = r.Next() & 0x1FFFFFFF;
                    indexSize = r.Next();
                    remaining -= 2;
                }
                if (s_render)
                    render::Draw(s_regs, initiator, indexBase, indexSize, s_vsSource, s_psSource);
                break;
            }
            case PM4_IM_LOAD:
            {
                uint32_t addrType = r.Next();
                uint32_t startSize = r.Next();
                LoadShader((addrType & 3) == 1, addrType & ~3u, startSize & 0xFFFF, nullptr);
                break;
            }
            case PM4_IM_LOAD_IMMEDIATE:
            {
                uint32_t type = r.Next();
                uint32_t startSize = r.Next();
                uint32_t dwords = startSize & 0xFFFF;
                std::vector<uint32_t> code(dwords);
                for (uint32_t i = 0; i < dwords && i + 2 < count; i++)
                    code[i] = r.Next();
                LoadShader((type & 3) == 1, 0, dwords, code.data());
                break;
            }
            case PM4_SET_CONSTANT:
            {
                uint32_t offsetType = r.Next();
                uint32_t index = offsetType & 0x7FF;
                static const uint32_t kBases[5] = { 0x4000, 0x4800, 0x4900, 0x4908, 0x2000 };
                uint32_t type = (offsetType >> 16) & 0xFF;
                if (type < 5)
                    for (uint32_t i = 0; i + 1 < count; i++)
                        WriteRegister(kBases[type] + index + i, r.Next());
                else
                    r.Skip(count - 1);
                break;
            }
            case PM4_SET_CONSTANT2:
            case PM4_SET_SHADER_CONSTANTS:
            {
                uint32_t index = r.Next() & 0xFFFF;
                for (uint32_t i = 0; i + 1 < count; i++)
                    WriteRegister(index + i, r.Next());
                break;
            }
            case PM4_LOAD_ALU_CONSTANT:
            {
                uint32_t address = r.Next() & 0x3FFFFFFF;
                uint32_t offsetType = r.Next();
                uint32_t size = r.Next() & 0xFFF;
                static const uint32_t kBases[5] = { 0x4000, 0x4800, 0x4900, 0x4908, 0x2000 };
                uint32_t type = (offsetType >> 16) & 0xFF;
                if (type < 5)
                {
                    const uint8_t* src = detail::Physical(address);
                    for (uint32_t i = 0; i < size; i++)
                    {
                        uint32_t v;
                        memcpy(&v, src + 4 * i, 4);
                        WriteRegister(kBases[type] + (offsetType & 0x7FF) + i, __builtin_bswap32(v));
                    }
                }
                break;
            }
            case PM4_SET_BIN_MASK_LO: s_binMask = (s_binMask & 0xFFFFFFFF00000000ull) | r.Next(); break;
            case PM4_SET_BIN_MASK_HI: s_binMask = (s_binMask & 0xFFFFFFFFull) | (uint64_t(r.Next()) << 32); break;
            case PM4_SET_BIN_SELECT_LO: s_binSelect = (s_binSelect & 0xFFFFFFFF00000000ull) | r.Next(); break;
            case PM4_SET_BIN_SELECT_HI: s_binSelect = (s_binSelect & 0xFFFFFFFFull) | (uint64_t(r.Next()) << 32); break;
            case PM4_SET_BIN_MASK: { uint64_t hi = r.Next(); s_binMask = (hi << 32) | r.Next(); break; }
            case PM4_SET_BIN_SELECT: { uint64_t hi = r.Next(); s_binSelect = (hi << 32) | r.Next(); break; }
            default:
                // ME_INIT, NOP, IM_LOAD(_IMMEDIATE), INVALIDATE_STATE, VIZ_QUERY, CONTEXT_UPDATE,
                // WAIT_FOR_IDLE, WAIT_IB_PFD_COMPLETE, ...: no effect without a renderer.
                r.Skip(count);
                break;
            }
            r.read = end; // keep in sync even if a handler read fewer dwords
            return true;
        }

        void ExecuteBuffer(Reader& r)
        {
            while (r.Count())
                if (!ExecutePacket(r))
                {
                    LOGE("[gpu] bad packet at %u/%u", r.read, r.write);
                    break;
                }
        }

        void WorkerLoop()
        {
            for (;;)
            {
                uint32_t write = s_writeIndex.load();
                if (write == 0xBAADF00D || write == s_readIndex)
                {
                    int64_t idleStart = QpcNow();
                    WaitForSingleObject(s_writeEvent, 2);
                    s_idleTicks += uint64_t(QpcNow() - idleStart);
                    continue;
                }
                Reader r{ detail::Physical(s_ringBase), s_ringSizeDwords, s_readIndex, write };
                ExecuteBuffer(r);
                s_readIndex = write;
                if (s_rptrWriteback)
                {
                    uint32_t v = __builtin_bswap32(s_readIndex);
                    memcpy(detail::Physical(s_rptrWriteback), &v, 4);
                }
            }
        }

        void StatsLoop()
        {
            for (;;)
            {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                LOGI("[gpu] native: %llu swaps, %llu draws (shaders known: both %llu, vs only %llu, ps only %llu; %zu registered; compiled %llu ok %llu failed)",
                     (unsigned long long)s_swaps.load(), (unsigned long long)s_draws.load(),
                     (unsigned long long)s_drawsKnown.load(), (unsigned long long)s_drawsVsOnly.load(),
                     (unsigned long long)s_drawsPsOnly.load(), RegisteredShaderCount(),
                     (unsigned long long)s_compiledOk.load(), (unsigned long long)s_compiledFailed.load());
            }
        }
    }

    bool UseNative()
    {
        static const bool native = [] {
            // Native is the default; BAKUGAN_RENDERER=xenia selects the Xenia GPU module (fallback/comparison),
            // only available in builds configured with -DBAKUGAN_WITH_XENIA=ON.
            const char* r = getenv("BAKUGAN_RENDERER");
            bool xenia = r && _stricmp(r, "xenia") == 0;
#ifndef BAKUGAN_WITH_XENIA
            if (xenia)
                LOGW("BAKUGAN_RENDERER=xenia ignored: this build has no Xenia GPU module (configure.cmd -DBAKUGAN_WITH_XENIA=ON)");
            xenia = false;
#endif
            return !xenia;
        }();
        return native;
    }

    uint8_t* detail::Physical(uint32_t address)
    {
        return HostWritePointer(0xA0000000u | (address & 0x1FFFFFFFu));
    }

    bool Init(const char* title, uint32_t width, uint32_t height)
    {
        s_writeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!detail::PresenterInit(title, width, height))
            return false;
        std::thread(StatsLoop).detach();
        return true;
    }

    void InitializeRingBuffer(uint32_t ptr, uint32_t sizeLog2)
    {
        s_ringBase = ptr;
        s_ringSizeDwords = (1u << (sizeLog2 + 3)) / 4;
        s_writeIndex = 0; // see CommandProcessor::InitializeRingBuffer in Xenia (Bakugan patch)
        s_readIndex = 0;
        memset(detail::Physical(ptr), 0, s_ringSizeDwords * 4);
        // D3D may initialize the ring buffer more than once; there is a single worker.
        static std::atomic<bool> started{ false };
        if (!started.exchange(true))
            RunHostGuestThread("GPU command processor", WorkerLoop);
    }

    void EnableReadPointerWriteBack(uint32_t ptr, uint32_t) { s_rptrWriteback = ptr; }

    void SetInterruptCallback(uint32_t callback, uint32_t userData)
    {
        s_interruptData = userData;
        s_interruptCallback = callback;
    }

    void UpdateWritePointer(uint32_t value)
    {
        s_writeIndex = value;
        SetEvent(s_writeEvent);
    }

    namespace
    {
        std::atomic<int64_t> s_vblankQpc{ 0 };
        std::atomic<uint32_t> s_vblankCount{ 0 };
    }

    void MarkVblank()
    {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        s_vblankQpc = now.QuadPart;
        s_vblankCount++;
        s_counter++;
        s_regs[REG_D1MODE_V_COUNTER] += 720;
        Interrupt(0, 2);
    }

    uint64_t detail::CommandProcessorIdleTicks() { return s_idleTicks.load(); }

    void detail::CommandProcessorLastVblank(int64_t& qpc, uint32_t& count)
    {
        // Count first: a vblank in between leaves a time newer than the count, never older.
        count = s_vblankCount.load();
        qpc = s_vblankQpc.load();
    }
}
