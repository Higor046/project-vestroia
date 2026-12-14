#pragma once
// Shared runtime definitions: guest memory access, big-endian helpers, logging, import macro.

#include <ppc_config.h>
#include <ppc_context.h>

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>

namespace rt
{
    // Host pointer to the 4 GB guest address space (guest address 0).
    extern uint8_t* g_base;

    template <typename T>
    inline T* g2h(uint32_t guest) { return reinterpret_cast<T*>(g_base + guest); }

    inline uint32_t h2g(const void* host) { return uint32_t(reinterpret_cast<const uint8_t*>(host) - g_base); }

    template <typename T>
    inline T byteswap(T v)
    {
        if constexpr (sizeof(T) == 1) return v;
        else if constexpr (sizeof(T) == 2) { auto x = __builtin_bswap16(std::bit_cast<uint16_t>(v)); return std::bit_cast<T>(x); }
        else if constexpr (sizeof(T) == 4) { auto x = __builtin_bswap32(std::bit_cast<uint32_t>(v)); return std::bit_cast<T>(x); }
        else { auto x = __builtin_bswap64(std::bit_cast<uint64_t>(v)); return std::bit_cast<T>(x); }
    }

    // Big-endian value stored in guest memory.
    template <typename T>
    struct be
    {
        T raw;
        be() = default;
        be(T v) : raw(byteswap(v)) {}
        operator T() const { return byteswap(raw); }
        be& operator=(T v) { raw = byteswap(v); return *this; }
        T get() const { return byteswap(raw); }
    };
    static_assert(sizeof(be<uint32_t>) == 4);

    // Guest memory read/write helpers (big-endian)
    inline uint8_t  r8(uint32_t a)  { return *g2h<uint8_t>(a); }
    inline uint16_t r16(uint32_t a) { return __builtin_bswap16(*g2h<uint16_t>(a)); }
    inline uint32_t r32(uint32_t a) { return __builtin_bswap32(*g2h<uint32_t>(a)); }
    inline uint64_t r64(uint32_t a) { return __builtin_bswap64(*g2h<uint64_t>(a)); }
    inline void w8(uint32_t a, uint8_t v)   { *g2h<uint8_t>(a) = v; }
    inline void w16(uint32_t a, uint16_t v) { *g2h<uint16_t>(a) = __builtin_bswap16(v); }
    inline void w32(uint32_t a, uint32_t v) { *g2h<uint32_t>(a) = __builtin_bswap32(v); }
    inline void w64(uint32_t a, uint64_t v) { *g2h<uint64_t>(a) = __builtin_bswap64(v); }

    // ---- logging ----
    enum class LogLevel { Trace, Info, Warn, Error };
    void Log(LogLevel level, const char* fmt, ...);
    extern bool g_traceImports;
}

#define LOGT(...) do { if (::rt::g_traceImports) ::rt::Log(::rt::LogLevel::Trace, __VA_ARGS__); } while (0)
#define LOGI(...) ::rt::Log(::rt::LogLevel::Info, __VA_ARGS__)
#define LOGW(...) ::rt::Log(::rt::LogLevel::Warn, __VA_ARGS__)
#define LOGE(...) ::rt::Log(::rt::LogLevel::Error, __VA_ARGS__)

// Defines the host implementation of an imported kernel/XAM function.
// Arguments are in ctx.r3..r10 (ints/pointers) and ctx.f1.. (floats); result goes in ctx.r3.
// (C++ linkage, matching the PPC_EXTERN_FUNC declarations in the generated code.)
#define GUEST_IMPORT(name) PPC_FUNC(__imp__##name)

// NTSTATUS values
constexpr uint32_t STATUS_SUCCESS = 0x00000000;
constexpr uint32_t STATUS_PENDING = 0x00000103;
constexpr uint32_t STATUS_TIMEOUT = 0x00000102;
constexpr uint32_t STATUS_ALERTED = 0x00000101;
constexpr uint32_t STATUS_NO_MORE_FILES = 0x80000006;
constexpr uint32_t STATUS_UNSUCCESSFUL = 0xC0000001;
constexpr uint32_t STATUS_NOT_IMPLEMENTED = 0xC0000002;
constexpr uint32_t STATUS_INVALID_HANDLE = 0xC0000008;
constexpr uint32_t STATUS_INVALID_PARAMETER = 0xC000000D;
constexpr uint32_t STATUS_NO_SUCH_FILE = 0xC000000F;
constexpr uint32_t STATUS_END_OF_FILE = 0xC0000011;
constexpr uint32_t STATUS_NO_MEMORY = 0xC0000017;
constexpr uint32_t STATUS_ACCESS_DENIED = 0xC0000022;
constexpr uint32_t STATUS_OBJECT_TYPE_MISMATCH = 0xC0000024;
constexpr uint32_t STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034;
constexpr uint32_t STATUS_OBJECT_NAME_COLLISION = 0xC0000035;
constexpr uint32_t STATUS_OBJECT_PATH_NOT_FOUND = 0xC000003A;
constexpr uint32_t STATUS_SEMAPHORE_LIMIT_EXCEEDED = 0xC0000047;
constexpr uint32_t STATUS_INVALID_DEVICE_REQUEST = 0xC0000010;
constexpr uint32_t STATUS_BUFFER_TOO_SMALL = 0xC0000023;
constexpr uint32_t STATUS_INFO_LENGTH_MISMATCH = 0xC0000004;

// Win32 error codes (XAM functions return these)
constexpr uint32_t ERROR_SUCCESS = 0;
constexpr uint32_t ERROR_FILE_NOT_FOUND = 2;
constexpr uint32_t ERROR_PATH_NOT_FOUND = 3;
constexpr uint32_t ERROR_ACCESS_DENIED = 5;
constexpr uint32_t ERROR_INVALID_PARAMETER = 87;
constexpr uint32_t ERROR_INSUFFICIENT_BUFFER = 122;
constexpr uint32_t ERROR_ALREADY_EXISTS = 183;
constexpr uint32_t ERROR_NO_MORE_FILES = 18;
constexpr uint32_t ERROR_IO_PENDING = 997;
constexpr uint32_t ERROR_DEVICE_NOT_CONNECTED = 1167;
constexpr uint32_t ERROR_NOT_FOUND = 1168;
constexpr uint32_t ERROR_NO_SUCH_USER = 1317;
constexpr uint32_t ERROR_FUNCTION_FAILED = 1627;
constexpr uint32_t ERROR_CANCELLED = 1223;
constexpr uint32_t ERROR_NOT_LOGGED_ON = 1245;
