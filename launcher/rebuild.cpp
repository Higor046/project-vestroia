// Game build on the player's PC (see rebuild.h).
#include "rebuild.h"
#include "update.h"
#include "vestroia.h"

#include <fstream>
#include <mutex>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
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
        constexpr const char* kBootstrap = R"PS(param([string]$Dir, [string]$Repo, [string]$Commit, [string]$GameDir)
$ErrorActionPreference = "Continue"
$ProgressPreference = "SilentlyContinue"
try { $Host.UI.RawUI.WindowTitle = "Project Vestroia - recompilando o jogo" } catch {}
function Fail($t) { Write-Host ""; Write-Host "##FAIL $t" -ForegroundColor Red; Read-Host "Aperte Enter para fechar" | Out-Null; exit 1 }
function RefreshPath { $env:Path = [Environment]::GetEnvironmentVariable("Path", "Machine") + ";" + [Environment]::GetEnvironmentVariable("Path", "User") }
Write-Host "Project Vestroia - recompilar o jogo a partir dos SEUS arquivos (pasta game)" -ForegroundColor Yellow
Write-Host "Na primeira vez as ferramentas de compilacao sao instaladas (Visual Studio Build Tools C++, LLVM, CMake,"
Write-Host "Ninja, Python e Git: ~8 GB no disco C:) e o Windows pode pedir permissao de administrador."
Write-Host "A recompilacao leva de 15 a 40 minutos; as proximas atualizacoes sao bem mais rapidas."
Write-Host "Pode minimizar esta janela, mas nao feche."
RefreshPath
if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    if (-not (Get-Command winget -ErrorAction SilentlyContinue)) { Fail "winget nao encontrado: instale o 'Instalador de Aplicativo' pela Microsoft Store." }
    Write-Host ""; Write-Host "Instalando o Git..." -ForegroundColor Cyan
    winget install --id Git.Git -e --accept-package-agreements --accept-source-agreements --disable-interactivity
    RefreshPath
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) { Fail "nao foi possivel instalar o Git." }
}
$src = Join-Path $Dir "source"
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
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $src "tools\scripts\setup.ps1") -GameDir $(if ($GameDir) { $GameDir } else { Join-Path $Dir "game" }) -Deploy $Dir -InstallPrereqs -ResetSubmodules -NoPause
$code = $LASTEXITCODE
if ($code -ne 0) { Read-Host "Aperte Enter para fechar" | Out-Null }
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

    std::string GameCommit()
    {
        std::ifstream f(ExeDir() / "game_build.txt");
        std::string line;
        while (std::getline(f, line))
            if (line.rfind("commit: ", 0) == 0)
            {
                std::string c = line.substr(8);
                while (!c.empty() && (c.back() == '\r' || c.back() == ' '))
                    c.pop_back();
                return c;
            }
        return {};
    }

    bool HasSource()
    {
        std::error_code ec;
        return update::RepoRoot().empty() && fs::exists(ExeDir() / "source" / ".git", ec);
    }

    bool Start(std::string& error)
    {
        std::lock_guard lock(g_mutex);
        if (g_state == State::Running)
            return true;
        std::wstring cmd;
        fs::path repo = update::RepoRoot();
        if (!repo.empty())
        {
            cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + (repo / "tools" / "scripts" / "setup.ps1").wstring() +
                  L"\" -InstallPrereqs";
        }
        else
        {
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
        }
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
