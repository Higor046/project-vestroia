// Writes the player's PC configuration at the top of every log, so a log sent by a tester explains
// itself: OS, CPU, RAM, GPUs/driver, displays, controllers, disk, build. No user or computer names.
#include "common.h"

#include <cstdio>
#include <string>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dxgi1_6.h>
#include <intrin.h>
#include <wrl/client.h>
#include <xinput.h>

#pragma comment(lib, "dxgi.lib")

namespace rt
{
    namespace
    {
        std::string Narrow(const wchar_t* w)
        {
            std::string s;
            for (; *w; w++)
                s += *w < 0x80 ? char(*w) : '?';
            return s;
        }

        std::string CpuName()
        {
            int regs[4];
            char brand[49] = {};
            __cpuid(regs, 0x80000000);
            if (unsigned(regs[0]) < 0x80000004u)
                return "unknown";
            for (int i = 0; i < 3; i++)
            {
                __cpuid(regs, 0x80000002 + i);
                memcpy(brand + i * 16, regs, 16);
            }
            std::string s = brand;
            size_t a = s.find_first_not_of(' '), b = s.find_last_not_of(' ');
            return a == std::string::npos ? s : s.substr(a, b - a + 1);
        }

        std::string WindowsVersion()
        {
            using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
            OSVERSIONINFOW v = { sizeof(v) };
            if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))
                fn(&v);
            DWORD ubr = 0, size = sizeof(ubr);
            RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR", RRF_RT_REG_DWORD, nullptr, &ubr, &size);
            wchar_t display[64] = L"";
            DWORD dsize = sizeof(display);
            RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"DisplayVersion", RRF_RT_REG_SZ, nullptr, display, &dsize);
            char buf[128];
            snprintf(buf, sizeof(buf), "Windows %s %lu.%lu build %lu.%lu %s", v.dwBuildNumber >= 22000 ? "11" : "10",
                     v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber, ubr, Narrow(display).c_str());
            return buf;
        }
    }

    void LogSystemInfo(const char* renderer)
    {
        LOGI("==== System ====");
        // Executable's write time (__DATE__ here would only change when this file is recompiled).
        char built[32] = "unknown";
        wchar_t exePath[MAX_PATH];
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        WIN32_FILE_ATTRIBUTE_DATA fa;
        FILETIME local;
        SYSTEMTIME bt;
        if (GetFileAttributesExW(exePath, GetFileExInfoStandard, &fa) && FileTimeToLocalFileTime(&fa.ftLastWriteTime, &local) &&
            FileTimeToSystemTime(&local, &bt))
            snprintf(built, sizeof(built), "%04u-%02u-%02u %02u:%02u", bt.wYear, bt.wMonth, bt.wDay, bt.wHour, bt.wMinute);
        LOGI("build: %s, renderer: %s", built, renderer);
        LOGI("os: %s", WindowsVersion().c_str());

        SYSTEM_INFO si;
        GetNativeSystemInfo(&si);
        bool avx2 = IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE);
        LOGI("cpu: %s, %lu logical cores, AVX2 %s", CpuName().c_str(), si.dwNumberOfProcessors, avx2 ? "yes" : "no");

        MEMORYSTATUSEX mem = { sizeof(mem) };
        GlobalMemoryStatusEx(&mem);
        LOGI("ram: %.1f GB total, %.1f GB free", mem.ullTotalPhys / 1073741824.0, mem.ullAvailPhys / 1073741824.0);

        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
            for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++, adapter.Reset())
            {
                DXGI_ADAPTER_DESC1 d;
                if (FAILED(adapter->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                    continue;
                LARGE_INTEGER umd = {};
                char driver[48] = "unknown";
                if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
                    snprintf(driver, sizeof(driver), "%u.%u.%u.%u", HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart),
                             LOWORD(umd.LowPart));
                LOGI("gpu%u: %s, %.1f GB VRAM, vendor %04X device %04X, driver %s", i, Narrow(d.Description).c_str(),
                     d.DedicatedVideoMemory / 1073741824.0, d.VendorId, d.DeviceId, driver);
                Microsoft::WRL::ComPtr<IDXGIOutput> output;
                for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; o++, output.Reset())
                {
                    DXGI_OUTPUT_DESC od;
                    if (FAILED(output->GetDesc(&od)))
                        continue;
                    DEVMODEW dm = { };
                    dm.dmSize = sizeof(dm);
                    EnumDisplaySettingsW(od.DeviceName, ENUM_CURRENT_SETTINGS, &dm);
                    LOGI("  display%u: %ldx%ld @ %lu Hz", o, od.DesktopCoordinates.right - od.DesktopCoordinates.left,
                         od.DesktopCoordinates.bottom - od.DesktopCoordinates.top, dm.dmDisplayFrequency);
                }
            }
        }

        UINT dpi = GetDpiForSystem();
        LOGI("dpi scale: %u%%", dpi * 100 / 96);

        std::string pads;
        for (DWORD i = 0; i < 4; i++)
        {
            XINPUT_STATE st;
            if (XInputGetState(i, &st) == ERROR_SUCCESS)
                pads += (pads.empty() ? "" : ", ") + std::to_string(i);
        }
        LOGI("controllers (XInput): %s", pads.empty() ? "none" : pads.c_str());

        ULARGE_INTEGER freeBytes = {};
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        wchar_t drive[4] = { exe[0], L':', L'\\', 0 };
        if (GetDiskFreeSpaceExW(drive, &freeBytes, nullptr, nullptr))
            LOGI("disk %c: %.1f GB free", char(exe[0]), freeBytes.QuadPart / 1073741824.0);
        LOGI("================");
    }
}
