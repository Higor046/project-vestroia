// RecompLauncher support (see recomp.h).
#include "recomp.h"
#include "cloud.h"
#include "google_auth.h"
#include "rebuild.h"
#include "update.h"
#include "vestroia.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace vestroia::recomp
{
    namespace
    {
        // ---- output: the launcher reads stdout (a pipe); by hand from a console, that console ----
        HANDLE g_out = INVALID_HANDLE_VALUE;

        void OpenOutput()
        {
            g_out = GetStdHandle(STD_OUTPUT_HANDLE);
            if ((!g_out || g_out == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS))
            {
                g_out = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                SetConsoleOutputCP(CP_UTF8);
            }
        }

        void Print(const std::string& text)
        {
            if (!g_out || g_out == INVALID_HANDLE_VALUE)
                return;
            std::string line = text + "\n";
            DWORD written = 0;
            WriteFile(g_out, line.data(), DWORD(line.size()), &written, nullptr);
        }

        void Progress(double fraction, const std::string& text)
        {
            char head[32];
            snprintf(head, sizeof(head), "progress %.4g ", std::clamp(fraction, 0.0, 1.0)); // "progress 1 Already built", as the guide writes it
            Print(head + text);
        }

        // A file the player picked is wrong: the launcher marks that row and asks again.
        int WrongCopy(const std::string& reason)
        {
            Print("wrong-input game " + reason);
            return kWrongCopy;
        }

        std::string NotUsa()
        {
            return T("Esta não é a versão americana de Bakugan: Battle Brawlers para Xbox 360, a única que o Project Vestroia aceita.",
                     "This is not the USA release of Bakugan: Battle Brawlers for Xbox 360, the only one Project Vestroia accepts.");
        }

        std::string Percent(uint64_t done, uint64_t total)
        {
            return std::to_string(total ? int(done * 100 / total) : 0) + "%";
        }

        // ---- the player's copy -> <root>\game (0 .. 0.1 of the progress) ----
        constexpr double kCopyEnd = 0.10;

        int FromIso(const fs::path& iso, const fs::path& root)
        {
            std::error_code ec;
            fs::path partial = root / "game.partial";
            fs::remove_all(partial, ec);
            ExtractProgress progress;
            std::string error;
            std::atomic<bool> ok{ false }, finished{ false };
            std::thread worker([&] {
                ok = ExtractIso(iso, partial, &progress, error);
                finished = true;
            });
            const std::string what = T("Extraindo o jogo da sua ISO", "Extracting the game from your disc image");
            while (!finished)
            {
                uint64_t done = progress.done, total = progress.total;
                Progress(total ? kCopyEnd * double(done) / double(total) : 0.0, what + " " + Percent(done, total));
                for (int i = 0; i < 10 && !finished; ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            worker.join();
            if (!ok)
            {
                fs::remove_all(partial, ec);
                if (error.find("XDVDFS") != std::string::npos || error.find("default.xex") != std::string::npos)
                    return WrongCopy(T("Isto não é uma imagem de disco de Xbox 360 (.iso) com o jogo.", "This is not an Xbox 360 disc image (.iso) of the game."));
                Print(T("Não foi possível extrair a ISO: ", "Could not extract the disc image: ") + error);
                return 1;
            }
            if (Sha256File(partial / "default.xex") != kExpectedXexSha256)
            {
                fs::remove_all(partial, ec);
                return WrongCopy(NotUsa());
            }
            if (!PromoteGameFolder(root, error))
            {
                Print(T("Não foi possível instalar os arquivos do jogo: ", "Could not put the game files in place: ") + error);
                return 1;
            }
            return 0;
        }

        int FromFolder(const fs::path& folder, const fs::path& root)
        {
            std::error_code ec;
            if (!fs::exists(folder / "default.xex", ec))
                return WrongCopy(T("Essa pasta não tem o default.xex: escolha a pasta do jogo extraído ou a ISO.",
                                   "That folder has no default.xex: pick the extracted game's folder or the disc image."));
            if (Sha256File(folder / "default.xex") != kExpectedXexSha256)
                return WrongCopy(NotUsa());
            if (fs::equivalent(folder, root / "game", ec))
                return 0; // already where the game reads it
            uint64_t total = 0;
            for (auto it = fs::recursive_directory_iterator(folder, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
                if (it->is_regular_file(ec))
                    total += it->file_size(ec);
            ULARGE_INTEGER freeBytes = {};
            if (GetDiskFreeSpaceExW(root.c_str(), &freeBytes, nullptr, nullptr) && freeBytes.QuadPart < total + (256ull << 20))
            {
                Print(T("Falta espaço no disco: o jogo precisa de ", "Not enough disk space: the game needs ") + std::to_string((total >> 20) + 256) + " MB.");
                return 1;
            }
            fs::path partial = root / "game.partial";
            fs::remove_all(partial, ec);
            // Progress inside each file too: d00.arc is most of the game.
            struct Copy
            {
                std::string what;
                uint64_t before = 0, total = 0;
                std::chrono::steady_clock::time_point last;
                static DWORD CALLBACK Routine(LARGE_INTEGER, LARGE_INTEGER transferred, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE,
                                              LPVOID self)
                {
                    auto* c = static_cast<Copy*>(self);
                    auto now = std::chrono::steady_clock::now();
                    if (now - c->last > std::chrono::seconds(1))
                    {
                        c->last = now;
                        uint64_t done = c->before + uint64_t(transferred.QuadPart);
                        Progress(kCopyEnd * double(done) / double(std::max<uint64_t>(c->total, 1)), c->what + " " + Percent(done, c->total));
                    }
                    return PROGRESS_CONTINUE;
                }
            } job;
            job.what = T("Copiando os arquivos do jogo", "Copying the game files");
            job.total = total;
            job.last = std::chrono::steady_clock::now();
            for (auto it = fs::recursive_directory_iterator(folder, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
            {
                fs::path target = partial / fs::relative(it->path(), folder, ec);
                if (it->is_directory(ec))
                {
                    fs::create_directories(target, ec);
                    continue;
                }
                fs::create_directories(target.parent_path(), ec);
                if (!CopyFileExW(it->path().c_str(), target.c_str(), &Copy::Routine, &job, nullptr, 0))
                {
                    Print(T("Não foi possível copiar ", "Could not copy ") + Narrow(it->path().wstring()) + " (" + std::to_string(GetLastError()) + ")");
                    fs::remove_all(partial, ec);
                    return 1;
                }
                job.before += it->file_size(ec);
            }
            std::string error;
            if (ec || !PromoteGameFolder(root, error))
            {
                Print(T("Não foi possível instalar os arquivos do jogo: ", "Could not put the game files in place: ") + (ec ? ec.message() : error));
                fs::remove_all(partial, ec);
                return 1;
            }
            return 0;
        }

        // ---- the build (0.1 .. 1): setup.ps1's steps, weighted by how long they usually take ----
        const char* StepText(int step)
        {
            switch (step)
            {
            case 1: return T("Conferindo as ferramentas de compilação", "Checking the build tools");
            case 2: return T("Baixando as bibliotecas", "Downloading the libraries");
            case 3: return T("Baixando o FFmpeg (áudio)", "Downloading FFmpeg (audio)");
            case 4: return T("Compilando os recompiladores", "Building the recompilers");
            case 5: return T("Conferindo os arquivos do jogo", "Checking the game files");
            case 6: return T("Recompilando o código do jogo", "Recompiling the game's code");
            case 7: return T("Traduzindo os shaders", "Translating the shaders");
            default: return T("Compilando o jogo (a parte mais demorada)", "Compiling the game (the longest part)");
            }
        }

        struct BuildProgress
        {
            int step = 0, total = 8;
            double lastShown = -1;
            std::chrono::steady_clock::time_point lastAt;
            std::string failure;

            double StepStart(int n) const
            {
                static const double weights[] = { 8, 4, 3, 6, 1, 18, 10, 50 }; // setup.ps1's 8 steps
                double before = 0, all = 0;
                for (int i = 1; i <= total; ++i)
                {
                    double w = total == 8 ? weights[i - 1] : 1.0;
                    all += w;
                    if (i < n)
                        before += w;
                }
                return kCopyEnd + (1.0 - kCopyEnd) * 0.99 * before / all;
            }

            void Show(double fraction, const std::string& text, bool force)
            {
                auto now = std::chrono::steady_clock::now();
                if (!force && (fraction - lastShown < 0.002 || now - lastAt < std::chrono::seconds(1)))
                    return;
                lastShown = fraction;
                lastAt = now;
                Progress(fraction, text);
            }

            void Line(const std::string& line)
            {
                if (line.rfind("##STEP ", 0) == 0)
                {
                    int n = 0, t = 0;
                    if (sscanf_s(line.c_str() + 7, "%d/%d", &n, &t) == 2 && n >= 1 && t >= n)
                    {
                        step = n, total = t;
                        Show(StepStart(n), StepText(n), true);
                    }
                    return;
                }
                if (line.rfind("##FAIL ", 0) == 0)
                {
                    failure = line.substr(7);
                    return;
                }
                if (line.rfind("##DONE", 0) == 0)
                    return;
                Print("  " + line); // the full log, and a sign of life for the launcher's one-hour watch
                // Ninja's "[done/all]" during the compilation steps.
                int done = 0, all = 0;
                if (step >= 1 && line[0] == '[' && sscanf_s(line.c_str(), "[%d/%d]", &done, &all) == 2 && all > 0 && done <= all)
                {
                    double from = StepStart(step), to = step < total ? StepStart(step + 1) : kCopyEnd + (1.0 - kCopyEnd) * 0.99;
                    Show(from + (to - from) * done / all, std::string(StepText(step)) + " " + std::to_string(done) + "/" + std::to_string(all), false);
                }
            }
        };

        int Prepare(int argc, wchar_t** argv)
        {
            fs::path copy;
            bool tools = false;
            for (int i = 2; i < argc; ++i)
            {
                std::wstring a = argv[i];
                if (a.rfind(L"--game=", 0) == 0)
                    copy = a.substr(7);
                else if (a == L"--game" && i + 1 < argc)
                    copy = argv[++i];
                else if (a == L"--install-tools")
                    tools = true;
            }
            if (!update::RepoRoot().empty())
            {
                Print("--prepare is for a release folder, not a source checkout.");
                return 1;
            }
            const fs::path root = ExeDir();
            SetCurrentDirectoryW(root.c_str()); // FindGameRoot looks at the working folder first
            std::error_code ec;
            Progress(0, T("Conferindo a sua cópia do jogo", "Checking your copy of the game"));
            if (!copy.empty())
            {
                if (!fs::exists(copy, ec))
                    return WrongCopy(T("Esse arquivo não existe mais.", "That file is not there any more."));
                int code = fs::is_directory(copy, ec) ? FromFolder(copy, root) : FromIso(copy, root);
                if (code)
                    return code;
            }
            if (!fs::exists(root / "game" / "default.xex", ec))
            {
                Print(T("Os arquivos do jogo não estão nesta pasta: escolha a sua cópia (a ISO ou a pasta com o default.xex).",
                        "The game files are not in this folder: pick your copy (the disc image or the folder with default.xex)."));
                return 1;
            }
            if (copy.empty() && Sha256File(root / "game" / "default.xex") != kExpectedXexSha256)
                return WrongCopy(NotUsa());
            Progress(kCopyEnd, T("Arquivos do jogo prontos", "Game files ready"));

            // Built for this release already: nothing to do (an update that does not touch the game only moves the stamp).
            const std::string commit = BuildCommit();
            if (rebuild::GamePresent() && !commit.empty())
            {
                if (rebuild::GameCommit() == commit)
                {
                    Progress(1, "Already built");
                    return 0;
                }
                if (!rebuild::GameCommit().empty() && fs::exists(root / "source" / ".git", ec))
                {
                    rebuild::Plan plan = rebuild::AnalyzeNow(true);
                    std::string error;
                    if (plan.status == rebuild::Plan::Status::Ready && !plan.NeedsBuild() && rebuild::MarkCurrent(error))
                    {
                        Progress(1, "Already built");
                        return 0;
                    }
                }
            }

            // A build cut short never looks finished: game_build.txt (the launcher's "done" file) comes back at its end.
            fs::remove(root / "game_build.txt", ec);
            Progress(kCopyEnd, T("Baixando o código-fonte do Project Vestroia", "Downloading the Project Vestroia source code"));
            BuildProgress progress;
            int code = rebuild::RunHidden(tools, [&](const std::string& line) { progress.Line(line); });
            if (code != 0 || !rebuild::GamePresent() || !fs::exists(root / "game_build.txt", ec))
            {
                if (progress.failure.find("instale:") != std::string::npos && !tools)
                    Print(T("Faltam ferramentas de compilação: marque a opção do Visual Studio Build Tools e configure de novo.",
                            "Build tools are missing: tick the Visual Studio Build Tools option and set up again."));
                Print(T("A compilação do jogo parou: ", "The game build stopped: ") +
                      (progress.failure.empty() ? T("código ", "code ") + std::to_string(code) : progress.failure));
                return code ? code : 1;
            }
            Progress(1, T("Jogo compilado", "Game built"));
            return 0;
        }

        int Play(int argc, wchar_t** argv)
        {
            const fs::path repo = update::RepoRoot();
            const fs::path exe = (repo.empty() ? ExeDir() : repo / "build") / "Bakugan.exe";
            SetCurrentDirectoryW(ExeDir().c_str());
            fs::path root = FindGameRoot();
            if (!rebuild::GamePresent() || root.empty())
            {
                Print(T("O jogo ainda não foi compilado nesta pasta.", "The game has not been built in this folder yet."));
                return kNotBuilt;
            }
            // The player's own launch options go to the game.
            std::wstring cmd = L"\"" + exe.wstring() + L"\"";
            for (int i = 2; i < argc; ++i)
                cmd += L" \"" + std::wstring(argv[i]) + L"\"";
            STARTUPINFOW si = { sizeof(si) };
            PROCESS_INFORMATION pi = {};
            BOOL started;
            {
                cloud::SwapLock lock; // never while the save is being replaced
                started = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, root.c_str(), &si, &pi);
            }
            if (!started)
            {
                Print(T("Não foi possível abrir o jogo.", "Could not start the game."));
                return 1;
            }
            if (cloud::Auto() && google::SignedIn())
                cloud::StartHelper(root, pi.dwProcessId); // the player's own Drive, if they signed in from this launcher
            CloseHandle(pi.hThread);
            WaitForSingleObject(pi.hProcess, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess);
            return int(code);
        }
    }

    bool Active()
    {
        wchar_t value[8] = {};
        DWORD n = GetEnvironmentVariableW(L"RECOMPLAUNCHER", value, 8);
        return n == 1 && value[0] == L'1';
    }

    bool CommandLine(int argc, wchar_t** argv, int& code)
    {
        const std::wstring what = argc > 1 ? argv[1] : L"";
        if (what != L"--prepare" && what != L"--play")
            return false;
        OpenOutput();
        code = what == L"--prepare" ? Prepare(argc, argv) : Play(argc, argv);
        return true;
    }
}
