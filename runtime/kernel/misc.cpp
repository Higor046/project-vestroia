// Kernel imports: time, Rtl*, Xex*, config, DPCs, debug output, printf family, crypto.
#include "objects.h"
#include "thread.h"
#include "../loader.h"
#include "../memory.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <random>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>

using namespace rt;

namespace rt
{
    std::string ReadAnsiString(uint32_t ansiString);

    // Host TSC frequency (mftb is recompiled to __rdtsc).
    uint64_t TscFrequency()
    {
        static const uint64_t freq = []
        {
            LARGE_INTEGER f, a, b;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&a);
            uint64_t t0 = __rdtsc();
            Sleep(50);
            QueryPerformanceCounter(&b);
            uint64_t t1 = __rdtsc();
            double secs = double(b.QuadPart - a.QuadPart) / double(f.QuadPart);
            uint64_t hz = uint64_t(double(t1 - t0) / secs);
            LOGI("TSC frequency: %.3f MHz", hz / 1e6);
            return hz;
        }();
        return freq;
    }

    // ---- KeTimeStampBundle updater ----
    void StartTimeStampThread()
    {
        std::thread([]
        {
            SetHostThreadName("KeTimeStampBundle");
            uint32_t a = KeTimeStampBundleAddress();
            if (!a)
                return;
            for (;;)
            {
                uint64_t it = InterruptTime100ns();
                w64(a + 0x00, it);
                w64(a + 0x08, SystemTime100ns());
                w32(a + 0x10, uint32_t(it / 10000));
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }).detach();
    }

    // ---- guest printf ----
    // Arguments are 8-byte slots: first from GPRs (starting at a given register), then from the
    // stack parameter area (r1 + 0x50 + 8*n), or from a va_list (pointer to 8-byte slots).
    struct GuestArgs
    {
        PPCContext* ctx = nullptr;
        int nextReg = 0;         // index into r3..r10
        uint32_t vaList = 0;     // if non-zero, read sequential slots from here

        uint64_t Next()
        {
            if (vaList)
            {
                uint64_t v = r64(vaList);
                vaList += 8;
                return v;
            }
            if (nextReg < 8)
            {
                PPCRegister* regs[] = { &ctx->r3, &ctx->r4, &ctx->r5, &ctx->r6, &ctx->r7, &ctx->r8, &ctx->r9, &ctx->r10 };
                return regs[nextReg++]->u64;
            }
            uint64_t v = r64(ctx->r1.u32 + 0x50 + (nextReg - 8) * 8); // stack parameter area
            nextReg++;
            return v;
        }
    };

    std::string FormatGuest(uint32_t fmt, GuestArgs& args)
    {
        std::string out;
        const char* f = g2h<const char>(fmt);
        char spec[32];
        char buf[512];
        while (*f)
        {
            if (*f != '%')
            {
                out += *f++;
                continue;
            }
            const char* start = f++;
            if (*f == '%') { out += '%'; f++; continue; }

            std::string flags;
            while (*f && strchr("-+ #0", *f)) flags += *f++;
            std::string width;
            if (*f == '*') { width = std::to_string(int32_t(args.Next())); f++; }
            else while (isdigit((unsigned char)*f)) width += *f++;
            std::string prec;
            if (*f == '.')
            {
                prec = ".";
                f++;
                if (*f == '*') { prec += std::to_string(int32_t(args.Next())); f++; }
                else while (isdigit((unsigned char)*f)) prec += *f++;
            }
            int longness = 0; // 0 int, 1 long(32), 2 64-bit, -1 short, -2 char
            bool wide = false;
            for (;;)
            {
                if (*f == 'h') { longness = longness == -1 ? -2 : -1; f++; }
                else if (*f == 'l') { if (longness == 1) longness = 2; else { longness = 1; } f++; }
                else if (*f == 'L' || *f == 'q' || *f == 'j') { longness = 2; f++; }
                else if (*f == 'z' || *f == 't') { f++; }
                else if (f[0] == 'I' && f[1] == '6' && f[2] == '4') { longness = 2; f += 3; }
                else if (f[0] == 'I' && f[1] == '3' && f[2] == '2') { longness = 1; f += 3; }
                else break;
            }
            char conv = *f ? *f++ : 0;
            std::string base = "%" + flags + width + prec;

            switch (conv)
            {
            case 'd': case 'i':
            {
                uint64_t v = args.Next();
                if (longness == 2) { snprintf(spec, sizeof(spec), "%sll%c", base.c_str(), conv); snprintf(buf, sizeof(buf), spec, (long long)v); }
                else { snprintf(spec, sizeof(spec), "%s%c", base.c_str(), conv); snprintf(buf, sizeof(buf), spec, longness == -1 ? int(int16_t(v)) : longness == -2 ? int(int8_t(v)) : int(int32_t(v))); }
                out += buf;
                break;
            }
            case 'u': case 'x': case 'X': case 'o':
            {
                uint64_t v = args.Next();
                if (longness == 2) { snprintf(spec, sizeof(spec), "%sll%c", base.c_str(), conv); snprintf(buf, sizeof(buf), spec, (unsigned long long)v); }
                else { snprintf(spec, sizeof(spec), "%s%c", base.c_str(), conv); snprintf(buf, sizeof(buf), spec, longness == -1 ? unsigned(uint16_t(v)) : longness == -2 ? unsigned(uint8_t(v)) : unsigned(uint32_t(v))); }
                out += buf;
                break;
            }
            case 'p':
                snprintf(buf, sizeof(buf), "%08X", uint32_t(args.Next()));
                out += buf;
                break;
            case 'c': case 'C':
                out += char(args.Next());
                break;
            case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A':
            {
                uint64_t bits = args.Next();
                double d;
                memcpy(&d, &bits, 8);
                snprintf(spec, sizeof(spec), "%s%c", base.c_str(), conv);
                snprintf(buf, sizeof(buf), spec, d);
                out += buf;
                break;
            }
            case 's': case 'S':
            {
                uint32_t p = uint32_t(args.Next());
                wide = (conv == 'S') || longness == 1;
                std::string s;
                if (!p) s = "(null)";
                else if (!wide) s = g2h<const char>(p);
                else for (uint32_t a = p; r16(a); a += 2) { uint16_t c = r16(a); s += c < 0x80 ? char(c) : '?'; }
                if (!prec.empty() && prec.size() > 1)
                {
                    size_t n = size_t(atoi(prec.c_str() + 1));
                    if (s.size() > n) s.resize(n);
                }
                snprintf(spec, sizeof(spec), "%%%s%ss", flags.c_str(), width.c_str());
                snprintf(buf, sizeof(buf), spec, s.c_str());
                out += s.size() >= sizeof(buf) - 1 ? s : std::string(buf);
                break;
            }
            case 'n':
                w32(uint32_t(args.Next()), uint32_t(out.size()));
                break;
            default:
                out.append(start, f);
                break;
            }
        }
        return out;
    }

    // ---- DPCs ----
    // X_KDPC: 0x0 u16 type, 0x2 u8 selector, 0x3 u8 cpu, 0x4 LIST_ENTRY, 0xC routine, 0x10 context,
    //         0x14 arg1, 0x18 arg2
    struct DpcRequest { uint32_t dpc, arg1, arg2; };
    static std::mutex s_dpcMutex;
    static std::condition_variable s_dpcCv;
    static std::deque<DpcRequest> s_dpcQueue;

    void StartDpcThread()
    {
        RunHostGuestThread("DPC", []
        {
            for (;;)
            {
                DpcRequest r;
                {
                    std::unique_lock lock(s_dpcMutex);
                    s_dpcCv.wait(lock, [] { return !s_dpcQueue.empty(); });
                    r = s_dpcQueue.front();
                    s_dpcQueue.pop_front();
                }
                w8(r.dpc + 0x2, 0); // no longer queued
                uint32_t routine = r32(r.dpc + 0xC), context = r32(r.dpc + 0x10);
                CallGuest(routine, { r.dpc, context, r.arg1, r.arg2 });
            }
        });
    }
}

// ---------------------------------------------------------------------------
// Time
// ---------------------------------------------------------------------------
GUEST_IMPORT(KeQuerySystemTime) { if (ctx.r3.u32) w64(ctx.r3.u32, SystemTime100ns()); }
GUEST_IMPORT(KeQueryPerformanceFrequency) { ctx.r3.u64 = TscFrequency(); }

// TIME_FIELDS: year, month, day, hour, minute, second, milliseconds, weekday (be<u16> each)
GUEST_IMPORT(RtlTimeToTimeFields)
{
    uint64_t t = r64(ctx.r3.u32);
    FILETIME ft{ DWORD(t), DWORD(t >> 32) };
    SYSTEMTIME st;
    FileTimeToSystemTime(&ft, &st);
    uint32_t o = ctx.r4.u32;
    w16(o + 0, st.wYear); w16(o + 2, st.wMonth); w16(o + 4, st.wDay); w16(o + 6, st.wHour);
    w16(o + 8, st.wMinute); w16(o + 10, st.wSecond); w16(o + 12, st.wMilliseconds); w16(o + 14, st.wDayOfWeek);
}

GUEST_IMPORT(RtlTimeFieldsToTime)
{
    uint32_t i = ctx.r3.u32;
    SYSTEMTIME st{};
    st.wYear = r16(i + 0); st.wMonth = r16(i + 2); st.wDay = r16(i + 4); st.wHour = r16(i + 6);
    st.wMinute = r16(i + 8); st.wSecond = r16(i + 10); st.wMilliseconds = r16(i + 12);
    FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) { ctx.r3.u64 = 0; return; }
    w64(ctx.r4.u32, (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
    ctx.r3.u64 = 1;
}

// ---------------------------------------------------------------------------
// Rtl
// ---------------------------------------------------------------------------
GUEST_IMPORT(RtlInitAnsiString)
{
    uint32_t s = ctx.r3.u32, src = ctx.r4.u32;
    uint16_t len = src ? uint16_t(strlen(g2h<const char>(src))) : 0;
    w16(s, len);
    w16(s + 2, src ? len + 1 : 0);
    w32(s + 4, src);
}

GUEST_IMPORT(RtlNtStatusToDosError)
{
    uint32_t st = ctx.r3.u32;
    uint32_t e;
    switch (st)
    {
    case STATUS_SUCCESS: e = 0; break;
    case STATUS_PENDING: e = ERROR_IO_PENDING; break;
    case STATUS_TIMEOUT: e = 258; break;
    case STATUS_OBJECT_NAME_NOT_FOUND: case STATUS_NO_SUCH_FILE: e = ERROR_FILE_NOT_FOUND; break;
    case STATUS_OBJECT_PATH_NOT_FOUND: e = ERROR_PATH_NOT_FOUND; break;
    case STATUS_ACCESS_DENIED: e = ERROR_ACCESS_DENIED; break;
    case STATUS_INVALID_HANDLE: e = 6; break;
    case STATUS_NO_MEMORY: e = 8; break;
    case STATUS_END_OF_FILE: e = 38; break;
    case STATUS_OBJECT_NAME_COLLISION: e = ERROR_ALREADY_EXISTS; break;
    case STATUS_NO_MORE_FILES: e = ERROR_NO_MORE_FILES; break;
    case STATUS_BUFFER_TOO_SMALL: e = ERROR_INSUFFICIENT_BUFFER; break;
    case STATUS_INVALID_PARAMETER: e = ERROR_INVALID_PARAMETER; break;
    default: e = (st & 0xC0000000) == 0xC0000000 ? 317 : st; break;
    }
    ctx.r3.u64 = e;
}

// RtlMultiByteToUnicodeN(unicode_out, max_bytes, out_bytes*, mb_in, mb_bytes)
GUEST_IMPORT(RtlMultiByteToUnicodeN)
{
    uint32_t out = ctx.r3.u32, max = ctx.r4.u32, outLen = ctx.r5.u32, in = ctx.r6.u32, inLen = ctx.r7.u32;
    uint32_t n = std::min(max / 2, inLen);
    for (uint32_t i = 0; i < n; i++)
        w16(out + i * 2, r8(in + i));
    if (outLen) w32(outLen, n * 2);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// RtlUnicodeToMultiByteN(mb_out, max_bytes, out_bytes*, unicode_in, unicode_bytes)
GUEST_IMPORT(RtlUnicodeToMultiByteN)
{
    uint32_t out = ctx.r3.u32, max = ctx.r4.u32, outLen = ctx.r5.u32, in = ctx.r6.u32, inLen = ctx.r7.u32;
    uint32_t n = std::min(max, inLen / 2);
    for (uint32_t i = 0; i < n; i++)
    {
        uint16_t c = r16(in + i * 2);
        w8(out + i, c < 0x100 ? uint8_t(c) : '?');
    }
    if (outLen) w32(outLen, n);
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(RtlImageXexHeaderField)
{
    ctx.r3.u64 = FindXexHeaderField(ctx.r3.u32, ctx.r4.u32);
}

// RtlFillMemoryUlong(dst, length, pattern)
GUEST_IMPORT(RtlFillMemoryUlong)
{
    for (uint32_t i = 0; i < ctx.r4.u32 / 4; i++)
        w32(ctx.r3.u32 + i * 4, ctx.r5.u32);
}

// RtlCompareMemoryUlong(src, length, pattern) -> bytes matching
GUEST_IMPORT(RtlCompareMemoryUlong)
{
    uint32_t n = 0;
    for (; n + 4 <= ctx.r4.u32; n += 4)
        if (r32(ctx.r3.u32 + n) != ctx.r5.u32)
            break;
    ctx.r3.u64 = n;
}

GUEST_IMPORT(RtlCompareMemory)
{
    uint32_t n = 0;
    for (; n < ctx.r5.u32; n++)
        if (r8(ctx.r3.u32 + n) != r8(ctx.r4.u32 + n))
            break;
    ctx.r3.u64 = n;
}

GUEST_IMPORT(RtlRaiseException)
{
    uint32_t rec = ctx.r3.u32;
    uint32_t code = r32(rec);
    if (code == 0x406D1388) // MSVC SetThreadName
    {
        uint32_t info = rec + 0x14; // ExceptionInformation
        if (r32(info) == 0x1000)
        {
            uint32_t name = r32(info + 4);
            if (name)
                LOGI("Thread name: %s", g2h<const char>(name));
        }
        return;
    }
    LOGE("RtlRaiseException(code=%08X, flags=%08X, address=%08X) - continuing", code, r32(rec + 4), r32(rec + 0xC));
}

GUEST_IMPORT(RtlCaptureContext) { LOGW("RtlCaptureContext stubbed"); }
GUEST_IMPORT(RtlUnwind) { LOGE("RtlUnwind called - SEH unwinding is not supported"); }
GUEST_IMPORT(__C_specific_handler) { ctx.r3.u64 = 1; /* ExceptionContinueSearch */ }

GUEST_IMPORT(KeBugCheck)
{
    LOGE("KeBugCheck(%08X)", ctx.r3.u32);
    __debugbreak();
    ExitProcess(1);
}

GUEST_IMPORT(KeBugCheckEx)
{
    LOGE("KeBugCheckEx(%08X, %08X, %08X, %08X, %08X)", ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
    __debugbreak();
    ExitProcess(1);
}

GUEST_IMPORT(HalReturnToFirmware)
{
    LOGI("HalReturnToFirmware(%u) - exiting", ctx.r3.u32);
    ExitProcess(0);
}

GUEST_IMPORT(KiApcNormalRoutineNop) {}
GUEST_IMPORT(KeLockL2) { ctx.r3.u64 = 0; }
GUEST_IMPORT(KeUnlockL2) {}

GUEST_IMPORT(KeInitializeDpc)
{
    uint32_t dpc = ctx.r3.u32;
    w16(dpc, 19);
    w8(dpc + 2, 0);
    w8(dpc + 3, 0);
    w32(dpc + 0xC, ctx.r4.u32);
    w32(dpc + 0x10, ctx.r5.u32);
}

GUEST_IMPORT(KeInsertQueueDpc)
{
    uint32_t dpc = ctx.r3.u32;
    std::lock_guard lock(s_dpcMutex);
    if (r8(dpc + 2)) { ctx.r3.u64 = 0; return; } // already queued
    w8(dpc + 2, 1);
    w32(dpc + 0x14, ctx.r4.u32);
    w32(dpc + 0x18, ctx.r5.u32);
    s_dpcQueue.push_back({ dpc, ctx.r4.u32, ctx.r5.u32 });
    s_dpcCv.notify_one();
    ctx.r3.u64 = 1;
}

// ---------------------------------------------------------------------------
// Debug output / printf family
// ---------------------------------------------------------------------------
GUEST_IMPORT(DbgPrint)
{
    GuestArgs args{ &ctx, 1 };
    std::string s = FormatGuest(ctx.r3.u32, args);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    LOGI("[DbgPrint] %s", s.c_str());
    ctx.r3.u64 = 0;
}

GUEST_IMPORT(DbgBreakPoint) { LOGW("DbgBreakPoint"); }

// sprintf(buffer, format, ...)
GUEST_IMPORT(sprintf)
{
    GuestArgs args{ &ctx, 2 };
    std::string s = FormatGuest(ctx.r4.u32, args);
    memcpy(g2h<char>(ctx.r3.u32), s.c_str(), s.size() + 1);
    ctx.r3.u64 = s.size();
}

// vsprintf(buffer, format, va_list)
GUEST_IMPORT(vsprintf)
{
    GuestArgs args{ &ctx, 8, ctx.r5.u32 };
    std::string s = FormatGuest(ctx.r4.u32, args);
    memcpy(g2h<char>(ctx.r3.u32), s.c_str(), s.size() + 1);
    ctx.r3.u64 = s.size();
}

// _vsnprintf(buffer, count, format, va_list)
GUEST_IMPORT(_vsnprintf)
{
    GuestArgs args{ &ctx, 8, ctx.r6.u32 };
    std::string s = FormatGuest(ctx.r5.u32, args);
    uint32_t count = ctx.r4.u32;
    if (s.size() < count)
    {
        memcpy(g2h<char>(ctx.r3.u32), s.c_str(), s.size() + 1);
        ctx.r3.u64 = s.size();
    }
    else
    {
        memcpy(g2h<char>(ctx.r3.u32), s.c_str(), count);
        ctx.r3.u64 = uint64_t(-1);
    }
}

// ---------------------------------------------------------------------------
// Config / Xex
// ---------------------------------------------------------------------------

// ExGetXConfigSetting(category, setting, buffer, buffer_size, required_size*)
GUEST_IMPORT(ExGetXConfigSetting)
{
    uint16_t cat = uint16_t(ctx.r3.u32), setting = uint16_t(ctx.r4.u32);
    uint32_t buf = ctx.r5.u32, size = ctx.r6.u32, req = ctx.r7.u32;
    uint32_t value = 0, valueSize = 4;
    switch ((cat << 16) | setting)
    {
    case 0x00020002: value = 0x00001000; break; // secured: AV region (NTSC-U)
    case 0x00030001: value = 0; break;          // user: time zone bias
    case 0x00030009: value = 1; break;          // user: language = English
    case 0x0003000A: value = 0x00040000; break; // user: video flags (widescreen)
    case 0x0003000B: value = 0x00010001; break; // user: audio flags (stereo / dolby digital)
    case 0x0003000C: value = 0x40; break;       // user: retail flags
    case 0x0003000E: value = 103; valueSize = 1; break; // user: country = USA
    default:
        LOGW("ExGetXConfigSetting(%u, %u) unknown, returning zeros", cat, setting);
        valueSize = std::min<uint32_t>(size, 4);
        break;
    }
    if (buf && size)
    {
        memset(g2h<void>(buf), 0, size);
        if (valueSize == 1) w8(buf, uint8_t(value));
        else if (valueSize == 2 && size >= 2) w16(buf, uint16_t(value));
        else if (size >= 4) w32(buf, value);
    }
    if (req) w16(req, uint16_t(valueSize));
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(ExRegisterTitleTerminateNotification) {}

GUEST_IMPORT(XexCheckExecutablePrivilege)
{
    uint32_t priv = ctx.r3.u32;
    uint32_t flags = FindXexHeaderField(g_module.xexHeader, 0x00030000);
    ctx.r3.u64 = priv < 32 ? ((flags >> priv) & 1) : 0;
}

// XexGetModuleHandle(name, handle*)
GUEST_IMPORT(XexGetModuleHandle)
{
    std::string name = ctx.r3.u32 ? g2h<const char>(ctx.r3.u32) : "";
    if (name.empty() || _stricmp(name.c_str(), "default.xex") == 0)
    {
        w32(ctx.r4.u32, g_module.ldrEntry);
        ctx.r3.u64 = STATUS_SUCCESS;
        return;
    }
    LOGW("XexGetModuleHandle(%s): not found", name.c_str());
    w32(ctx.r4.u32, 0);
    ctx.r3.u64 = STATUS_NO_SUCH_FILE;
}

// XexGetModuleSection(handle, name, data*, size*)
GUEST_IMPORT(XexGetModuleSection)
{
    std::string name = g2h<const char>(ctx.r4.u32);
    uint32_t res = FindXexHeaderField(g_module.xexHeader, 0x000002FF);
    if (res)
    {
        uint32_t count = (r32(res) - 4) / 16;
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t e = res + 4 + i * 16;
            if (strncmp(g2h<const char>(e), name.c_str(), 8) == 0)
            {
                w32(ctx.r5.u32, r32(e + 8));
                w32(ctx.r6.u32, r32(e + 12));
                ctx.r3.u64 = STATUS_SUCCESS;
                return;
            }
        }
    }
    LOGW("XexGetModuleSection(%s): not found", name.c_str());
    ctx.r3.u64 = 0xC0000225; // STATUS_NOT_FOUND
}

GUEST_IMPORT(XexGetProcedureAddress)
{
    LOGW("XexGetProcedureAddress(%08X, ord %u) unsupported", ctx.r3.u32, ctx.r4.u32);
    w32(ctx.r5.u32, 0);
    ctx.r3.u64 = STATUS_NOT_IMPLEMENTED;
}

GUEST_IMPORT(XexLoadImage) { LOGW("XexLoadImage(%s) unsupported", g2h<const char>(ctx.r3.u32)); ctx.r3.u64 = STATUS_NO_SUCH_FILE; }
GUEST_IMPORT(XexUnloadImage) { ctx.r3.u64 = STATUS_SUCCESS; }

// ---------------------------------------------------------------------------
// Crypto (minimal)
// ---------------------------------------------------------------------------
GUEST_IMPORT(XeCryptRandom)
{
    static std::mt19937 rng{ std::random_device{}() };
    for (uint32_t i = 0; i < ctx.r4.u32; i++)
        w8(ctx.r3.u32 + i, uint8_t(rng()));
}
