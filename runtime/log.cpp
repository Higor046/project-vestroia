#include "common.h"
#include "kernel/thread.h"

#include <algorithm>
#include <cstdarg>
#include <filesystem>
#include <vector>
#include <mutex>
#include <set>
#include <string>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace rt
{
    bool g_traceImports = false;
    static std::mutex s_logMutex;
    static FILE* s_logFile = nullptr;
    static std::filesystem::path s_logPath; // this run's log file

    std::filesystem::path LogFilePath() { return s_logPath; }

    // Each run writes logsakugan_<date>_<time>.log next to `path`; `path` itself (bakugan.log) is a
    // hard link to the newest one, so tools that read bakugan.log keep working. Keeps the newest 30.
    void LogOpen(const char* path)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path latest = fs::absolute(path, ec);
        fs::path dir = latest.parent_path() / "logs";
        fs::create_directories(dir, ec);
        SYSTEMTIME st;
        GetLocalTime(&st);
        char name[64];
        snprintf(name, sizeof(name), "bakugan_%04u-%02u-%02u_%02u-%02u-%02u.log", st.wYear, st.wMonth, st.wDay, st.wHour,
                 st.wMinute, st.wSecond);
        fs::path dated = dir / name;
        s_logFile = _wfopen(dated.c_str(), L"w");
        if (!s_logFile)
        {
            s_logFile = fopen(path, "w"); // fallback: single log
            s_logPath = latest;
            return;
        }
        s_logPath = dated;
        fs::remove(latest, ec);
        if (!CreateHardLinkW(latest.c_str(), dated.c_str(), nullptr))
        {
            // No hard links (e.g. FAT drive): leave a pointer to the dated file instead.
            if (FILE* f = _wfopen(latest.c_str(), L"w"))
            {
                fprintf(f, "log of this run: %s\n", dated.string().c_str());
                fclose(f);
            }
        }
        // Rotation: keep the 30 newest dated logs (names sort by time).
        std::vector<fs::path> logs;
        for (auto& e : fs::directory_iterator(dir, ec))
            if (e.path().filename().string().rfind("bakugan_", 0) == 0 && e.path().extension() == ".log")
                logs.push_back(e.path());
        std::sort(logs.begin(), logs.end());
        for (size_t i = 0; i + 30 < logs.size(); i++)
            fs::remove(logs[i], ec);
    }

    void Log(LogLevel level, const char* fmt, ...)
    {
        char msg[2048];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);

        static const char* tags[] = { "T", "I", "W", "E" };
        static const DWORD start = GetTickCount();
        char line[2200];
        snprintf(line, sizeof(line), "[%7.3f][%s][t%u] %s\n", (GetTickCount() - start) / 1000.0, tags[int(level)],
                 CurrentThreadId(), msg);

        std::lock_guard lock(s_logMutex);
        if (level != LogLevel::Trace || g_traceImports)
            fputs(line, stderr);
        if (s_logFile)
        {
            fputs(line, s_logFile);
            // Flush warnings at once and everything else at least once per second, so the log
            // survives the process being killed.
            static DWORD lastFlush = 0;
            DWORD now = GetTickCount();
            if (level >= LogLevel::Warn || now - lastFlush >= 1000)
            {
                fflush(s_logFile);
                lastFlush = now;
            }
        }
    }

    void LogFlush()
    {
        std::lock_guard lock(s_logMutex);
        if (s_logFile)
            fflush(s_logFile);
    }

    // Called by generated stubs for unimplemented imports.
    void StubCalled(const char* name, PPCContext& ctx)
    {
        static std::mutex m;
        static std::set<std::string> seen;
        bool first;
        {
            std::lock_guard lock(m);
            first = seen.insert(name).second;
        }
        if (first || g_traceImports)
            Log(LogLevel::Warn, "STUB %s(%08X, %08X, %08X, %08X) -> 0", name, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
    }
}
