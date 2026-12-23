# Project Vestroia updater for a source checkout, started by the launcher's "Atualizar agora" button
# (launcher/update.cpp). Waits for the launcher to close, pulls origin/main, regenerates what the new
# commits need, builds and reopens the launcher. Also runs by hand: tools\scripts\update.ps1
#   update.ps1 [-WaitPid <launcher pid>] [-Launcher <ProjectVestroia.exe>] [-NoBuild] [-NoPause]
param(
    [int]$WaitPid = 0,
    [string]$Launcher = "",
    [switch]$NoBuild,
    [switch]$NoPause
)
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Set-Location $root
try { $Host.UI.RawUI.WindowTitle = "Project Vestroia - atualização" } catch {}

function Step($text) { Write-Host ""; Write-Host "== $text" -ForegroundColor Cyan }
function Finish($code, $text) {
    Write-Host ""
    if ($code -eq 0) { Write-Host $text -ForegroundColor Green } else { Write-Host "ERRO: $text" -ForegroundColor Red }
    # build.cmd compiles build\: a launcher from another build folder (build_launcher\ = launcher only) would come
    # back still old, see itself behind origin/main and start this script again, forever. Open the one just built.
    $built = Join-Path $root "build\ProjectVestroia.exe"
    $launcherDir = if ($Launcher) { [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($Launcher)) } else { "" }
    if ($code -eq 0 -and -not $NoBuild -and (Test-Path $built) -and
        -not $launcherDir.Equals((Join-Path $root "build"), [StringComparison]::OrdinalIgnoreCase)) {
        if ($Launcher) { Write-Host "Abrindo o launcher de build\ (o que foi compilado agora), não o de $(Split-Path -Parent $Launcher)." }
        $Launcher = $built
    }
    if ($code -eq 0 -and $Launcher -and (Test-Path $Launcher)) {
        Start-Process -FilePath $Launcher -WorkingDirectory (Split-Path -Parent $Launcher)
        Start-Sleep -Seconds 3
    } elseif (-not $NoPause) {
        Read-Host "Aperte Enter para fechar" | Out-Null
    }
    exit $code
}

Write-Host "Project Vestroia - atualização" -ForegroundColor Yellow
if ($WaitPid) {
    Write-Host "Esperando o launcher fechar..."
    try { Wait-Process -Id $WaitPid -Timeout 30 -ErrorAction Stop } catch {}
}

# The build replaces Bakugan.exe and ProjectVestroia.exe: they must not be running (never closed from here).
$buildDirs = Get-ChildItem $root -Directory -Filter "build*" | ForEach-Object { $_.FullName + "\" }
$warned = $false
while ($true) {
    $running = Get-Process -Name Bakugan, ProjectVestroia -ErrorAction SilentlyContinue | Where-Object {
        $p = $_.Path; $p -and ($buildDirs | Where-Object { $p.StartsWith($_, [StringComparison]::OrdinalIgnoreCase) })
    }
    if (-not $running) { break }
    if (-not $warned) { Write-Host "Feche o jogo / o launcher para continuar ($($running.Name -join ', '))..." -ForegroundColor Yellow; $warned = $true }
    Start-Sleep -Seconds 2
}

Step "Baixando a versão nova (git pull)"
$old = (git rev-parse HEAD).Trim()
git pull --ff-only --autostash --no-tags origin main
if ($LASTEXITCODE -ne 0) {
    Finish 1 "git pull falhou. Se você mudou arquivos do projeto, salve/commite as mudanças e tente de novo."
}
$new = (git rev-parse HEAD).Trim()
$changed = @()
if ($old -ne $new) {
    git --no-pager log --no-merges --format="  - %s" "$old..$new"
    $changed = @(git diff --name-only $old $new)
} else {
    Write-Host "O código já estava atualizado; só falta compilar."
}

# Third-party submodules (ImGui, miniz, SDL) moved to another commit.
if ($changed | Where-Object { $_ -match '^(third_party/|\.gitmodules$)' }) {
    Step "Atualizando bibliotecas (submódulos)"
    git submodule update --init --recursive -- third_party
    if ($LASTEXITCODE -ne 0) { Finish 1 "git submodule update falhou." }
}

# Recompilation tools changed: they are patched copies (patches/*.patch) built by hand.
if ($changed | Where-Object { $_ -match '^(patches/|tools/XenonRecomp$|tools/XenosRecomp$)' }) {
    Write-Host ""
    Write-Host "AVISO: as ferramentas XenonRecomp/XenosRecomp mudaram (patches/). Recompile-as como em docs\PIPELINE.md antes de jogar." -ForegroundColor Yellow
}

# Function list / switch tables changed: regenerate the recompiled code (ppc\) from the game's default.xex.
if ($changed | Where-Object { $_ -match '^config/(bakugan|switch_tables)\.toml$' }) {
    Step "Recompilando o código do jogo (XenonRecomp)"
    $recomp = Join-Path $root "tools\XenonRecomp\build\XenonRecomp\XenonRecomp.exe"
    if (-not (Test-Path $recomp)) { Finish 1 "XenonRecomp.exe não encontrado ($recomp)." }
    if (-not (Test-Path (Join-Path $root "game\default.xex"))) { Finish 1 "game\default.xex não encontrado: instale o jogo pelo launcher primeiro." }
    & $recomp config\bakugan.toml tools\XenonRecomp\XenonUtils\ppc_context.h
    if ($LASTEXITCODE -ne 0) { Finish 1 "XenonRecomp falhou." }
}

if ($changed | Where-Object { $_ -match '^tools/scripts/(extract_containers|find_shader_containers)\.py$' }) {
    Write-Host ""
    Write-Host "AVISO: a extração de shaders mudou; gere shaders_pc\ de novo como em docs\PIPELINE.md." -ForegroundColor Yellow
}

if (-not $NoBuild) {
    Step "Compilando (pode levar alguns minutos)"
    & cmd /c "`"$root\build.cmd`""
    if ($LASTEXITCODE -ne 0) { Finish 1 "a compilação falhou (veja as mensagens acima)." }
}

Finish 0 "Atualizado: $($new.Substring(0, 7)). Abrindo o launcher..."
