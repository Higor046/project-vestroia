// Bakugan: Battle Brawlers - native PC runtime for the statically recompiled X360 executable.
#include "../runtime/common.h"
#include "../runtime/loader.h"
#include "../runtime/memory.h"
#include "../runtime/kernel/game_achievements.h"
#include "../runtime/kernel/thread.h"
#include "../runtime/kernel/translation.h"
#include "../runtime/xenia_glue/xe_glue.h"
#include "../runtime/gpu/gpu.h"
#include "first_run.h"
#include "gamepad.h"
#include "input/kbm.h"
#include "vestroia.h"

#include <chrono>
#include <csignal>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>

#pragma comment(lib, "dbghelp.lib")

namespace fs = std::filesystem;

namespace rt
{
    void LogOpen(const char* path);
    void LogSystemInfo(const char* renderer);
    void LogFlush();
    void StartTimeStampThread();
    void StartDpcThread();
    uint64_t TscFrequency();
    void DumpAllThreads(std::string (*symbolize)(uint64_t));
    fs::path LogFilePath();
    void HostAudioLoadSettings();
    extern fs::path g_gameRoot;
    extern fs::path g_userRoot;
}

using namespace rt;

static std::string SymbolFor(DWORD64 addr)
{
    // DbgHelp is single-threaded
    static std::recursive_mutex dbghelpMutex;
    std::lock_guard lock(dbghelpMutex);
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    char out[400];
    if (SymFromAddr(GetCurrentProcess(), addr, &disp, sym))
        snprintf(out, sizeof(out), "%s+0x%llX", sym->Name, disp);
    else
        snprintf(out, sizeof(out), "%016llX", addr);
    return out;
}

namespace rt
{
    std::string SymbolizeHost(uint64_t address) { return SymbolFor(address); }
}

// Minidump (thread stacks + registers, no guest memory) next to the log, then a message box telling
// the player which files to send. ep == nullptr: dump of the current state (abort/terminate).
static void WriteDumpAndReport(EXCEPTION_POINTERS* ep)
{
    fs::path log = LogFilePath();
    fs::path dump = log;
    dump.replace_extension(".dmp");
    HANDLE f = CreateFileW(dump.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool written = false;
    if (f != INVALID_HANDLE_VALUE)
    {
        MINIDUMP_EXCEPTION_INFORMATION mei = { GetCurrentThreadId(), ep, FALSE };
        written = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                                    MINIDUMP_TYPE(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules),
                                    ep ? &mei : nullptr, nullptr, nullptr);
        CloseHandle(f);
        if (!written)
            DeleteFileW(dump.c_str());
    }
    LOGE("crash dump: %s", written ? dump.string().c_str() : "not written");
    LogFlush();
    app::ReportCrash(log, written ? dump : fs::path());
}

static LONG CALLBACK CrashHandler(EXCEPTION_POINTERS* ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Ignore C++ exceptions (ThreadExit) and debugger/thread-name notifications.
    if (code == 0xE06D7363 || code == 0x406D1388 || code == DBG_PRINTEXCEPTION_C || code == 0x4001000A)
        return EXCEPTION_CONTINUE_SEARCH;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_BREAKPOINT)
        return EXCEPTION_CONTINUE_SEARCH;

    static std::atomic<bool> inHandler{ false };
    if (inHandler.exchange(true))
        return EXCEPTION_CONTINUE_SEARCH;

    LOGE("==== CRASH: exception %08lX at %s", code, SymbolFor(DWORD64(ep->ExceptionRecord->ExceptionAddress)).c_str());
    if (code == EXCEPTION_ACCESS_VIOLATION)
    {
        uint64_t fault = ep->ExceptionRecord->ExceptionInformation[1];
        uint64_t b = uint64_t(g_base);
        if (fault >= b && fault < b + PPC_MEMORY_SIZE)
            LOGE("     %s guest address %08llX", ep->ExceptionRecord->ExceptionInformation[0] ? "write to" : "read from", fault - b);
        else
            LOGE("     %s host address %016llX (outside guest memory - likely an unmapped indirect call)",
                 ep->ExceptionRecord->ExceptionInformation[0] ? "write to" : "read from", fault);
    }
    if (PPCContext* c = CurrentContext())
        LOGE("     guest thread %u: r1=%08X r3=%08X r4=%08X r5=%08X r13=%08X", CurrentThreadId(), c->r1.u32, c->r3.u32,
             c->r4.u32, c->r5.u32, c->r13.u32);

    // Host stack walk (recompiled functions show up as __imp__sub_XXXXXXXX)
    void* frames[48];
    USHORT n = RtlCaptureStackBackTrace(0, 48, frames, nullptr);
    CONTEXT copy = *ep->ContextRecord;
    STACKFRAME64 sf{};
    sf.AddrPC.Offset = copy.Rip; sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = copy.Rbp; sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = copy.Rsp; sf.AddrStack.Mode = AddrModeFlat;
    for (int i = 0; i < 32 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &sf, &copy,
                                          nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr); i++)
        LOGE("     #%02d %s", i, SymbolFor(sf.AddrPC.Offset).c_str());
    (void)n;
    LogFlush();
    WriteDumpAndReport(ep);
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_CONTINUE_SEARCH;
}

// abort()/std::terminate end in a fail-fast that vectored handlers never see: log the stack first.
static void LogStackAndDie(const char* what)
{
    LOGE("==== %s", what);
    void* frames[48];
    USHORT n = RtlCaptureStackBackTrace(1, 48, frames, nullptr);
    for (USHORT i = 0; i < n; i++)
        LOGE("     #%02d %s", i, SymbolFor(DWORD64(frames[i])).c_str());
    LogFlush();
    WriteDumpAndReport(nullptr);
    TerminateProcess(GetCurrentProcess(), 3);
}

static fs::path ExeDir()
{
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(buf).parent_path();
}

int main(int argc, char** argv)
{
    fs::path game, user;
    // Development layout (started from the project root, which has game\): log in the working
    // directory, as the test tools expect. Packaged: next to the executable.
    std::string defaultLog = fs::exists("game/default.xex") ? std::string("bakugan.log") : (ExeDir() / "bakugan.log").string();
    const char* logPath = defaultLog.c_str();
    int dumpAfter = 0;
    fs::path extractIso, extractTo;
    fs::path archiveMedia, archiveOut, archiveList; // --archive-extract (tools/modkit/arc.py)
    // GUI-subsystem build: no console of our own. Output goes to the terminal we were started from,
    // or to a new console with --console; the log file (logs\) always has everything.
    bool wantConsole = false;
    for (int i = 1; i < argc; i++)
        if (std::string(argv[i]) == "--console")
            wantConsole = true;
    if (AttachConsole(ATTACH_PARENT_PROCESS) || (wantConsole && AllocConsole()))
    {
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
    }
    for (int i = 1; i < argc; i++)
    {
        std::string a = argv[i];
        if (a == "--console") continue;
        if (a == "--game" && i + 1 < argc) game = argv[++i];
        else if (a == "--user" && i + 1 < argc) user = argv[++i];
        else if (a == "--trace") g_traceImports = true;
        else if (a == "--log" && i + 1 < argc) logPath = argv[++i];
        else if (a == "--dump-after" && i + 1 < argc) dumpAfter = atoi(argv[++i]);
        else if (a == "--extract-iso" && i + 2 < argc) { extractIso = argv[++i]; extractTo = argv[++i]; }
        else if (a == "--archive-extract" && i + 3 < argc) { archiveMedia = argv[++i]; archiveOut = argv[++i]; archiveList = argv[++i]; }
        else
        {
            printf("usage: bakugan [--game <extracted game dir>] [--user <data dir>] [--trace] [--log file]\n"
                   "               [--extract-iso <iso> <dir>]\n"
                   "               [--archive-extract <game\\media> <out dir> <list file: one archive name per line>]\n");
            return 1;
        }
    }
    // Files of the game's archive, unpacked, for mods (tools/modkit/arc.py). Nothing else runs, no log.
    if (!archiveMedia.empty())
    {
        std::ifstream list(archiveList);
        int done = 0, failed = 0;
        for (std::string name; std::getline(list, name);)
        {
            if (!name.empty() && name.back() == '\r')
                name.pop_back();
            if (name.empty())
                continue;
            const auto data = rt::translation::GameFile(archiveMedia, name);
            const fs::path out = archiveOut / fs::path(vestroia::Widen(name));
            std::error_code ec;
            fs::create_directories(out.parent_path(), ec);
            std::ofstream f(out, std::ios::binary);
            if (data.empty() || !f.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size())))
            {
                printf("failed: %s\n", name.c_str());
                failed++;
                continue;
            }
            done++;
        }
        printf("%d extracted, %d failed\n", done, failed);
        return failed ? 1 : 0;
    }

    LogOpen(logPath);
    LogSystemInfo(gpu::UseNative() ? "native" : "xenia");
    {
        // Controllers (Xbox, DualShock 4, DualSense...) through SDL3; settings.ini [input] merge_pads.
        vestroia::Settings settings = vestroia::LoadSettings();
        vestroia::pad::SetLogCallback([](const char* text) { LOGI("%s", text); });
        vestroia::pad::SetFirstPlayer(rt::kbm::Separate() ? 1 : 0);
        vestroia::pad::Start(settings.mergePads);
        HostAudioLoadSettings();
    }
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    // Last in the chain: xe::Memory's handler must see (and resolve) GPU write-watch faults first.
    AddVectoredExceptionHandler(0, CrashHandler);
    signal(SIGABRT, [](int) { LogStackAndDie("abort()"); });
    std::set_terminate([] { LogStackAndDie("std::terminate (uncaught exception?)"); });
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);

    if (!extractIso.empty())
        return app::ExtractIsoForTest(extractIso, extractTo) ? 0 : 1;

    // Files of the package itself (a partial unzip shows a black screen otherwise).
    if (!fs::exists(ExeDir() / "dxcompiler.dll") ||
        !(fs::exists(ExeDir() / "shaders_pc" / "shader_common.h") || fs::exists(ExeDir().parent_path() / "shaders_pc" / "shader_common.h")))
    {
        LOGE("package incomplete: dxcompiler.dll or shaders_pc\\ missing next to the executable");
        app::ShowError(L"Arquivos da recomp estão faltando (dxcompiler.dll ou a pasta shaders_pc). Extraia o pacote inteiro de novo.",
                       L"Recomp files are missing (dxcompiler.dll or the shaders_pc folder). Extract the whole package again.");
        return 1;
    }

    // Game files: --game, game\ in the working directory, next to the executable (player package),
    // or one level up (build\ in the source tree). None: ask for the player's ISO and extract it.
    if (game.empty())
    {
        for (fs::path candidate : { fs::path("game"), ExeDir() / "game", ExeDir().parent_path() / "game" })
            if (fs::exists(candidate / "default.xex"))
            {
                game = candidate;
                break;
            }
        if (game.empty())
        {
            game = ExeDir() / "game";
            if (!app::EnsureGameFiles(game, ExeDir()))
                return 1;
        }
    }
    else if (!fs::exists(game / "default.xex"))
    {
        app::ShowError(L"A pasta indicada em --game não contém o default.xex.", L"The --game folder does not contain default.xex.");
        return 1;
    }
    if (user.empty())
        user = game.parent_path() / "userdata";
    g_gameRoot = fs::absolute(game);
    g_userRoot = fs::absolute(user);
    fs::create_directories(g_userRoot);
    timeBeginPeriod(1);

    LOGI("Bakugan recomp runtime - game: %s, user data: %s", g_gameRoot.string().c_str(), g_userRoot.string().c_str());
    app::CheckGameVersion(g_gameRoot / "default.xex");

    if (!MemoryInit())
    {
        app::ShowError(L"Não foi possível reservar a memória do jogo. É necessário Windows 10 (versão 1803) ou mais novo, 64 bits.",
                       L"Could not reserve the game's memory. Windows 10 (version 1803) or newer, 64-bit, is required.");
        return 1;
    }
    if (!LoadXex(g_gameRoot / "default.xex"))
    {
        app::ShowError(L"Não foi possível carregar o default.xex (arquivo corrompido ou versão diferente).",
                       L"Could not load default.xex (corrupted file or a different version).");
        return 1;
    }
    achievements::Init(g_userRoot);
    if (!(gpu::UseNative() ? gpu::Init("Project Vestroia - Bakugan: Battle Brawlers", 1280, 720)
                            : xegpu::Init("Project Vestroia - Bakugan: Battle Brawlers (Xenia GPU)", 1280, 720)))
    {
        LOGE("GPU initialization failed (see bakugan_gpu.log)");
        app::ShowError(L"Não foi possível iniciar o Direct3D 12. Atualize o driver da placa de vídeo (é necessária uma GPU com DirectX 12).",
                       L"Could not start Direct3D 12. Update your graphics driver (a DirectX 12 GPU is required).");
        return 1;
    }

    TscFrequency();
    StartTimeStampThread();
    StartDpcThread();

    if (dumpAfter > 0)
    {
        std::thread([dumpAfter]
        {
            std::this_thread::sleep_for(std::chrono::seconds(dumpAfter));
            LOGI("==== thread dump after %d s", dumpAfter);
            DumpAllThreads([](uint64_t a) { return SymbolFor(a); });
            LogFlush();
        }).detach();
    }

    // Test of the crash report path: BAKUGAN_TEST_CRASH=<seconds> writes through a null pointer.
    if (const char* at = getenv("BAKUGAN_TEST_CRASH"))
    {
        int seconds = atoi(at);
        std::thread([seconds]
        {
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            LOGW("BAKUGAN_TEST_CRASH: crashing on purpose");
            *static_cast<volatile int*>(nullptr) = 1;
        }).detach();
    }

    // Diagnostics: BAKUGAN_DUMP_PHYS_AT=<seconds> writes the 512 MB of guest physical memory to
    // <userdata>/phys.bin (raw, big-endian, physical address = file offset).
    if (const char* at = getenv("BAKUGAN_DUMP_PHYS_AT"))
    {
        int seconds = atoi(at);
        std::thread([seconds]
        {
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            fs::path out = g_userRoot / "phys.bin";
            if (FILE* f = _wfopen(out.c_str(), L"wb"))
            {
                fwrite(HostWritePointer(0xA0000000), 1, kPhysicalSize, f);
                fclose(f);
                LOGI("Physical memory dumped to %s", out.string().c_str());
            }
            LogFlush();
        }).detach();
    }

    RunMainThread(g_module.entry, g_module.stackSize);
    LOGI("Exiting");
    LogFlush();
    return 0;
}
