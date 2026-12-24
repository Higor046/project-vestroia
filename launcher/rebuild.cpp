// Game build on the player's PC (see rebuild.h).
#include "rebuild.h"
#include "update.h"
#include "vestroia.h"

#include <atomic>
#include <fstream>
#include <functional>
#include <mutex>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace vestroia::rebuild
{
    namespace
    {
        std::mutex g_mutex;
        HANDLE g_process = nullptr;
        State g_state = State::Idle;
        int g_exitCode = 0;

        // Bootstrap: Git (winget), clone or fetch <dir>\source, check out the launcher's commit (falls
        // back to origin/main), then that commit's setup.ps1. Written to %TEMP% at every start.
        // -Hidden (RecompLauncher's setup step, RunHidden): no window to keep open, UTF-8 output. -NoTools: nothing is
        // installed with winget (a missing tool is an error).
        constexpr const char* kBootstrap = R"PS(param([string]$Dir, [string]$Repo, [string]$Commit, [string]$GameDir, [switch]$Hidden, [switch]$NoTools)
$ErrorActionPreference = "Continue"
$ProgressPreference = "SilentlyContinue"
if ($Hidden) { try { [Console]::OutputEncoding = [Text.Encoding]::UTF8 } catch {} }
try { $Host.UI.RawUI.WindowTitle = "Project Vestroia - recompilando o jogo" } catch {}
function Fail($t) { Write-Host ""; Write-Host "##FAIL $t" -ForegroundColor Red; if (-not $Hidden) { Read-Host "Aperte Enter para fechar" | Out-Null }; exit 1 }
function RefreshPath { $env:Path = [Environment]::GetEnvironmentVariable("Path", "Machine") + ";" + [Environment]::GetEnvironmentVariable("Path", "User") }
Write-Host "Project Vestroia - recompilar o jogo a partir dos SEUS arquivos (pasta game)" -ForegroundColor Yellow
$src = Join-Path $Dir "source"
if (Test-Path (Join-Path $src "build\build.ninja")) {
    Write-Host "Atualizacao: o que ja esta compilado e reaproveitado; so as partes que mudaram sao refeitas"
    Write-Host "(normalmente poucos minutos)."
} else {
    Write-Host "Na primeira vez as ferramentas de compilacao sao instaladas (Visual Studio Build Tools C++, LLVM, CMake,"
    Write-Host "Ninja, Python e Git: ~8 GB no disco C:) e o Windows pode pedir permissao de administrador."
    Write-Host "A recompilacao leva de 15 a 40 minutos; as proximas atualizacoes sao bem mais rapidas."
}
Write-Host "Pode minimizar esta janela, mas nao feche."
RefreshPath
if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    if ($NoTools) { Fail "o Git nao esta instalado." }
    if (-not (Get-Command winget -ErrorAction SilentlyContinue)) { Fail "winget nao encontrado: instale o 'Instalador de Aplicativo' pela Microsoft Store." }
    Write-Host ""; Write-Host "Instalando o Git..." -ForegroundColor Cyan
    winget install --id Git.Git -e --accept-package-agreements --accept-source-agreements --disable-interactivity
    RefreshPath
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) { Fail "nao foi possivel instalar o Git." }
}
Write-Host ""; Write-Host "Baixando o codigo-fonte do Project Vestroia..." -ForegroundColor Cyan
if (-not (Test-Path (Join-Path $src ".git"))) {
    git clone --filter=blob:none $Repo $src
    if ($LASTEXITCODE -ne 0) { Fail "git clone falhou (sem internet?)." }
} else {
    git -C $src fetch origin
    if ($LASTEXITCODE -ne 0) { Fail "git fetch falhou (sem internet?)." }
}
$target = "origin/main"
if ($Commit) {
    git -C $src cat-file -e "$Commit^{commit}" 2>$null
    if ($LASTEXITCODE -eq 0) { $target = $Commit }
}
git -C $src -c advice.detachedHead=false checkout --force $target
if ($LASTEXITCODE -ne 0) { Fail "git checkout $target falhou." }
$setupArgs = @("-GameDir", $(if ($GameDir) { $GameDir } else { Join-Path $Dir "game" }), "-Deploy", $Dir, "-ResetSubmodules", "-NoPause")
if (-not $NoTools) { $setupArgs += "-InstallPrereqs" }
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $src "tools\scripts\setup.ps1") @setupArgs
$code = $LASTEXITCODE
if ($code -ne 0 -and -not $Hidden) { Read-Host "Aperte Enter para fechar" | Out-Null }
exit $code
)PS";

        // game\ the launcher found (next to it, its parent or the working folder; see FindGameRoot).
        fs::path GameFiles()
        {
            fs::path root = FindGameRoot();
            return (root.empty() ? ExeDir() : root) / "game";
        }

        fs::path GameDir()
        {
            fs::path repo = update::RepoRoot();
            return repo.empty() ? ExeDir() : repo / "build";
        }

        fs::path BuildInfoFile() { return ExeDir() / "game_build.txt"; }

        // "<key>: value" line of game_build.txt.
        std::string BuildInfo(const char* key)
        {
            std::ifstream f(BuildInfoFile());
            std::string line, prefix = std::string(key) + ": ";
            while (std::getline(f, line))
                if (line.rfind(prefix, 0) == 0)
                {
                    std::string v = line.substr(prefix.size());
                    while (!v.empty() && (v.back() == '\r' || v.back() == ' '))
                        v.pop_back();
                    return v;
                }
            return {};
        }

        // ---- update plan ----
        std::mutex g_planMutex;
        Plan g_plan;
        std::atomic<bool> g_analyzing{ false };

        enum class Part { Other, Engine, Code, Shaders };

        bool StartsWith(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

        // What a changed path (git diff --name-only, '/' separators) makes the build redo.
        Part Classify(const std::string& path)
        {
            // Inputs of XenonRecomp (setup.ps1 step 6 stamp) and of XenosRecomp (step 7).
            if (path == "config/bakugan.toml" || path == "config/switch_tables.toml" || path == "patches/xenonrecomp.patch" ||
                StartsWith(path, "tools/XenonRecomp"))
                return Part::Code;
            if (path == "patches/xenosrecomp.patch" || StartsWith(path, "tools/XenosRecomp") || StartsWith(path, "tools/xexdump"))
                return Part::Shaders;
            // Not part of Bakugan.exe: the launcher, documentation, repository and test tooling. The build
            // scripts only matter when something is rebuilt anyway; gen_*.py run inside the game's build.
            if (StartsWith(path, "launcher/") || StartsWith(path, "docs/") || StartsWith(path, ".github/") || StartsWith(path, ".claude/") ||
                path == "assets/logo.png" || path == "LICENSE" || path == ".gitignore" || path == ".gitattributes" || path == "build_xenia.cmd" ||
                path == "recomplauncher.json")
                return Part::Other;
            if (StartsWith(path, "tools/scripts/") && !StartsWith(path, "tools/scripts/gen_") && path != "tools/scripts/vsenv.cmd")
                return Part::Other;
            if (path.size() > 3 && path.compare(path.size() - 3, 3, ".md") == 0)
                return Part::Other;
            return Part::Engine;
        }

        // CMakeLists.txt also builds the launcher: a change whose lines are all about it does not touch the game.
        bool LauncherOnlyCMake(const fs::path& src, const std::string& from, const std::string& to)
        {
            std::string out;
            if (update::Git(src, L"diff -U0 --no-color " + Widen(from) + L" " + Widen(to) + L" -- CMakeLists.txt", out, 30000) != 0)
                return false;
            bool any = false;
            for (const std::string& line : update::SplitLines(out))
            {
                if ((line[0] != '+' && line[0] != '-') || StartsWith(line, "+++") || StartsWith(line, "---") || line.size() < 2)
                    continue;
                if (line.find("ProjectVestroia") == std::string::npos && line.find("launcher/") == std::string::npos)
                    return false;
                any = true;
            }
            return any;
        }

        void Analyze(bool allowFetch)
        {
            Plan p;
            p.status = Plan::Status::Failed;
            p.from = GameCommit();
            p.to = BuildCommit();
            fs::path src = ExeDir() / "source";
            std::string out;
            auto has = [&](const std::string& c) { return update::Git(src, L"cat-file -e " + Widen(c) + L"^{commit}", out, 15000) == 0; };
            std::error_code ec;
            if (p.from.size() < 7 || p.to.size() < 7)
                p.error = "commit desconhecido";
            else if (!fs::exists(src / ".git", ec))
                p.error = "sem o codigo-fonte (source)";
            else
            {
                bool present = has(p.from) && has(p.to);
                if (!present && allowFetch)
                {
                    update::Git(src, L"fetch --quiet --no-tags origin", out, 180000);
                    present = has(p.from) && has(p.to);
                }
                std::wstring range = Widen(p.from) + L".." + Widen(p.to);
                if (!present)
                    p.error = allowFetch ? vestroia::T("versão não encontrada no GitHub", "version not found on GitHub") : vestroia::T("a versão nova ainda não foi baixada", "the new version is not downloaded yet");
                else if (update::Git(src, L"diff --name-only --no-renames " + Widen(p.from) + L" " + Widen(p.to), out, 60000) != 0)
                    p.error = "git diff falhou";
                else
                {
                    for (const std::string& path : update::SplitLines(out))
                        switch (path == "CMakeLists.txt" && LauncherOnlyCMake(src, p.from, p.to) ? Part::Other : Classify(path))
                        {
                        case Part::Code: p.code = true; break;
                        case Part::Shaders: p.shaders = true; break;
                        case Part::Engine: p.engineFiles++; break;
                        case Part::Other: p.otherFiles++; break;
                        }
                    if (update::Git(src, L"rev-list --count " + range, out, 15000) == 0)
                        p.commits = atoi(out.c_str());
                    if (update::Git(src, L"log --no-merges -n 8 --format=%s " + range, out, 15000) == 0)
                        p.titles = update::SplitLines(out);
                    p.status = Plan::Status::Ready;
                }
            }
            std::lock_guard lock(g_planMutex);
            g_plan = p;
        }
    }

    std::string GameBuilt() { return BuildInfo("built"); }

    void AnalyzeAsync(bool allowFetch)
    {
        if (g_analyzing.exchange(true))
            return;
        {
            std::lock_guard lock(g_planMutex);
            g_plan.status = Plan::Status::Checking;
        }
        std::thread([allowFetch] {
            Analyze(allowFetch);
            g_analyzing = false;
        }).detach();
    }

    Plan GetPlan()
    {
        std::lock_guard lock(g_planMutex);
        return g_plan;
    }

    bool MarkCurrent(std::string& error)
    {
        Plan p = GetPlan();
        if (p.status != Plan::Status::Ready || p.NeedsBuild() || p.from != GameCommit() || p.to != BuildCommit())
        {
            error = "plan out of date";
            return false;
        }
        // Keeps the date of the real compilation and the commit its code comes from.
        std::string built = BuildInfo("built"), code = BuildInfo("code");
        if (code.empty())
            code = p.from;
        SYSTEMTIME t;
        GetLocalTime(&t);
        char now[32];
        snprintf(now, sizeof(now), "%04d-%02d-%02d %02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
        fs::path file = BuildInfoFile(), temp = file;
        temp += ".tmp";
        {
            std::ofstream f(temp, std::ios::binary | std::ios::trunc);
            f << "commit: " << p.to << "\r\n";
            if (!built.empty())
                f << "built: " << built << "\r\n";
            f << "code: " << code << "\r\n";
            f << "updated: " << now << " (sem recompilar: a atualizacao nao muda o jogo)\r\n";
            if (!f)
            {
                error = "cannot write " + Narrow(temp.wstring());
                return false;
            }
        }
        if (!MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING))
        {
            error = "cannot replace game_build.txt (" + std::to_string(GetLastError()) + ")";
            return false;
        }
        std::lock_guard lock(g_planMutex);
        g_plan = Plan{};
        return true;
    }

    bool GamePresent()
    {
        std::error_code ec;
        fs::path dir = GameDir();
        if (!fs::exists(dir / "Bakugan.exe", ec) || !fs::exists(dir / "dxcompiler.dll", ec))
            return false;
        fs::path root = update::RepoRoot();
        return fs::exists((root.empty() ? dir : root) / "shaders_pc" / "shader_common.h", ec);
    }

    std::string GameCommit() { return BuildInfo("commit"); }

    bool HasSource()
    {
        std::error_code ec;
        return update::RepoRoot().empty() && fs::exists(ExeDir() / "source" / ".git", ec);
    }

    namespace
    {
        // The build's command line: setup.ps1 of the checkout, or the bootstrap (written to %TEMP%) for a package.
        bool BuildCommand(bool hidden, bool installTools, std::wstring& cmd, std::string& error)
        {
            // Started from PowerShell 7 (a terminal, a test), its module path would make Windows PowerShell load the
            // 7.x modules, and Expand-Archive fails there. Without the variable it uses its own.
            SetEnvironmentVariableW(L"PSModulePath", nullptr);
            fs::path repo = update::RepoRoot();
            if (!repo.empty())
            {
                cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + (repo / "tools" / "scripts" / "setup.ps1").wstring() + L"\"";
                if (installTools)
                    cmd += L" -InstallPrereqs";
                if (hidden)
                    cmd += L" -NoPause";
                return true;
            }
            wchar_t temp[MAX_PATH + 1];
            DWORD n = GetTempPathW(MAX_PATH + 1, temp);
            if (!n || n > MAX_PATH)
            {
                error = "no temp folder";
                return false;
            }
            fs::path script = fs::path(temp) / "vestroia_rebuild.ps1";
            {
                std::ofstream f(script, std::ios::binary | std::ios::trunc);
                f.write("\xEF\xBB\xBF", 3); // UTF-8 BOM: Windows PowerShell reads BOM-less scripts as ANSI
                f << kBootstrap;
                if (!f)
                {
                    error = "cannot write " + Narrow(script.wstring());
                    return false;
                }
            }
            std::wstring dir = ExeDir().wstring();
            cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + script.wstring() + L"\" -Dir \"" + dir + L"\" -Repo \"" +
                  Widen(std::string(kRepoUrl) + ".git") + L"\" -Commit \"" + Widen(BuildCommit()) + L"\" -GameDir \"" + GameFiles().wstring() + L"\"";
            if (hidden)
                cmd += L" -Hidden";
            if (!installTools)
                cmd += L" -NoTools";
            return true;
        }

        // Pipe bytes -> text: UTF-8 when valid (the bootstrap switches the console to it), else the OEM code page.
        std::string ToUtf8(const std::string& bytes)
        {
            if (bytes.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), int(bytes.size()), nullptr, 0) > 0)
                return bytes;
            int n = MultiByteToWideChar(CP_OEMCP, 0, bytes.data(), int(bytes.size()), nullptr, 0);
            std::wstring w(size_t(n), L'\0');
            MultiByteToWideChar(CP_OEMCP, 0, bytes.data(), int(bytes.size()), w.data(), n);
            return Narrow(w);
        }
    }

    int RunHidden(bool installTools, const std::function<void(const std::string&)>& line)
    {
        std::wstring cmd;
        std::string error;
        if (!BuildCommand(true, installTools, cmd, error))
        {
            line("##FAIL " + error);
            return 1;
        }
        SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
        HANDLE readEnd = nullptr, writeEnd = nullptr;
        if (!CreatePipe(&readEnd, &writeEnd, &sa, 0))
        {
            line("##FAIL CreatePipe failed");
            return 1;
        }
        SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
        HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
        STARTUPINFOW si = { sizeof(si) };
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = nul;
        si.hStdOutput = writeEnd;
        si.hStdError = writeEnd;
        PROCESS_INFORMATION pi = {};
        BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, ExeDir().c_str(), &si, &pi);
        DWORD startError = GetLastError();
        CloseHandle(writeEnd);
        if (nul != INVALID_HANDLE_VALUE)
            CloseHandle(nul);
        if (!started)
        {
            CloseHandle(readEnd);
            line("##FAIL CreateProcess failed (" + std::to_string(startError) + ")");
            return 1;
        }
        CloseHandle(pi.hThread);
        std::string pending;
        char buffer[4096];
        DWORD got = 0;
        auto flush = [&](bool all) {
            size_t start = 0;
            for (size_t i = 0; i < pending.size(); ++i)
                if (pending[i] == '\n' || pending[i] == '\r')
                {
                    if (i > start)
                        line(ToUtf8(pending.substr(start, i - start)));
                    start = i + 1;
                }
            pending.erase(0, start);
            if (all && !pending.empty())
            {
                line(ToUtf8(pending));
                pending.clear();
            }
        };
        while (ReadFile(readEnd, buffer, sizeof(buffer), &got, nullptr) && got)
        {
            pending.append(buffer, got);
            flush(false);
        }
        flush(true);
        CloseHandle(readEnd);
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        return int(code);
    }

    Plan AnalyzeNow(bool allowFetch)
    {
        Analyze(allowFetch);
        return GetPlan();
    }

    bool Start(std::string& error)
    {
        std::lock_guard lock(g_mutex);
        if (g_state == State::Running)
            return true;
        std::wstring cmd;
        if (!BuildCommand(false, true, cmd, error))
            return false;
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, ExeDir().c_str(), &si, &pi))
        {
            error = "CreateProcess failed (" + std::to_string(GetLastError()) + ")";
            return false;
        }
        CloseHandle(pi.hThread);
        if (g_process)
            CloseHandle(g_process);
        g_process = pi.hProcess;
        g_state = State::Running;
        return true;
    }

    State Poll(int* exitCode)
    {
        std::lock_guard lock(g_mutex);
        if (g_state == State::Running && g_process && WaitForSingleObject(g_process, 0) == WAIT_OBJECT_0)
        {
            DWORD code = 1;
            GetExitCodeProcess(g_process, &code);
            CloseHandle(g_process);
            g_process = nullptr;
            g_exitCode = int(code);
            g_state = code == 0 ? State::Done : State::Failed;
        }
        if (exitCode)
            *exitCode = g_exitCode;
        return g_state;
    }
}
