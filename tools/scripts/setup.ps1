# Project Vestroia setup: builds the playable game from the player's OWN game files.
# Nothing derived from the game is downloaded: the recompiled code (ppc\) and the shaders (shaders_pc\)
# are generated here from game\default.xex and game\media\shaders, then Bakugan.exe is compiled.
# Started by the launcher ("Recompilar o jogo"); also runs by hand.
#
#   setup.ps1 [-GameDir <folder with default.xex>] [-Deploy <folder>] [-InstallPrereqs] [-Force] [-NoPause]
#     -GameDir         game files (default: <repo>\game). Linked as <repo>\game (junction) when elsewhere.
#     -Deploy          copy Bakugan.exe, its DLLs and shaders_pc\ there (the launcher's folder).
#     -InstallPrereqs  install what is missing with winget (VS Build Tools C++, LLVM, CMake, Ninja, Python, Git).
#     -Force           regenerate ppc\ and shaders_pc\ even when up to date.
#     -ResetSubmodules undo local changes in the patched tools before updating them (launcher's own clone; never
#                      in a development checkout, it discards edits made there).
# Progress lines for the launcher: "##STEP <n>/<total> <text>", "##DONE", "##FAIL <text>".
param(
    [string]$GameDir = "",
    [string]$Deploy = "",
    [switch]$InstallPrereqs,
    [switch]$Force,
    [switch]$ResetSubmodules,
    [switch]$NoPause
)
$ErrorActionPreference = "Continue"   # native tools write progress to stderr; every step checks its result
$ProgressPreference = "SilentlyContinue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Set-Location $root
try { $Host.UI.RawUI.WindowTitle = "Project Vestroia - recompilando o jogo" } catch {}
$total = 8
$expectedXex = "7F47FF62B744239FB3C1B98BB9CA26AB38B3D33CD148BBA6D14C03739F7AB29B"
$started = Get-Date

function Step($n, $text) { Write-Host ""; Write-Host "##STEP $n/$total $text" -ForegroundColor Cyan }
function Fail($text) {
    Write-Host ""
    Write-Host "##FAIL $text" -ForegroundColor Red
    if (-not $NoPause) { Read-Host "Aperte Enter para fechar" | Out-Null }
    exit 1
}
function Check($what) { if ($LASTEXITCODE -ne 0) { Fail "$what falhou (código $LASTEXITCODE)." } }
function RefreshPath {
    $env:Path = [Environment]::GetEnvironmentVariable("Path", "Machine") + ";" + [Environment]::GetEnvironmentVariable("Path", "User")
}
function HashOf([string[]]$paths) {
    $sha = [Security.Cryptography.SHA256]::Create()
    $all = foreach ($p in $paths) { if (Test-Path $p) { (Get-FileHash $p -Algorithm SHA256).Hash } else { "none:$p" } }
    [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes(($all -join "|")))).Replace("-", "")
}
# Runs a command line inside the MSVC x64 + LLVM environment.
function InVs([string]$commandLine, [string]$what) {
    & cmd /c "call `"$root\tools\scripts\vsenv.cmd`" && $commandLine"
    Check $what
}

# CMake and Ninja keep absolute paths: a build folder that came from another place (the install was moved to
# another disk) is configured again from scratch. Only folders named "build" with a CMake cache are touched.
function DropMovedBuild([string]$source, [string]$build) {
    $cache = Join-Path $build "CMakeCache.txt"
    if (-not (Test-Path $cache)) { return }
    $line = Select-String -Path $cache -Pattern '^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$' | Select-Object -First 1
    if (-not $line) { return }
    $was = $line.Matches[0].Groups[1].Value.Replace('/', '\').TrimEnd('\')
    $is = (Resolve-Path $source).Path.TrimEnd('\')
    if ($was -ieq $is) { return }
    Write-Host "$build veio de $was`: vai ser compilado de novo nesta pasta" -ForegroundColor Yellow
    Remove-Item $build -Recurse -Force
}

# ---------------------------------------------------------------- 1. tools
Step 1 "Conferindo as ferramentas de compilação"
function FindVs {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) { return $null }
    $p = & $vswhere -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($p) { return $p } else { return $null }
}
function FindPython {
    foreach ($c in @("py", "python")) {
        $cmd = Get-Command $c -ErrorAction SilentlyContinue
        if (-not $cmd -or $cmd.Source -match 'WindowsApps') { continue }
        $pyArgs = if ($c -eq "py") { @("-3", "-c", "import sys; print(sys.executable)") } else { @("-c", "import sys; print(sys.executable)") }
        try { $exe = (& $cmd.Source @pyArgs 2>$null) } catch { $exe = $null }
        if ($LASTEXITCODE -eq 0 -and $exe) { return $exe.Trim() }
    }
    return $null
}
$tools = [ordered]@{
    "Visual Studio Build Tools (C++)" = @{ Test = { FindVs }; Id = "Microsoft.VisualStudio.2022.BuildTools";
        Extra = @("--override", "--wait --passive --norestart --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended") }
    "LLVM (clang-cl)" = @{ Test = { Test-Path "$env:ProgramFiles\LLVM\bin\clang-cl.exe" }; Id = "LLVM.LLVM" }
    "CMake"  = @{ Test = { (Get-Command cmake -ErrorAction SilentlyContinue) -or (Test-Path "$env:ProgramFiles\CMake\bin\cmake.exe") }; Id = "Kitware.CMake" }
    "Ninja"  = @{ Test = { Get-Command ninja -ErrorAction SilentlyContinue }; Id = "Ninja-build.Ninja" }
    "Python 3" = @{ Test = { FindPython }; Id = "Python.Python.3.12" }
    "Git"    = @{ Test = { Get-Command git -ErrorAction SilentlyContinue }; Id = "Git.Git" }
}
RefreshPath
$env:Path = "$env:ProgramFiles\LLVM\bin;$env:LOCALAPPDATA\Microsoft\WinGet\Links;$env:ProgramFiles\CMake\bin;" + $env:Path
$missing = @($tools.Keys | Where-Object { -not (& $tools[$_].Test) })
if ($missing) {
    Write-Host ("Faltando: " + ($missing -join ", ")) -ForegroundColor Yellow
    if (-not $InstallPrereqs) { Fail ("instale: " + ($missing -join ", ") + " (ou rode com -InstallPrereqs).") }
    if (-not (Get-Command winget -ErrorAction SilentlyContinue)) { Fail "winget não encontrado (instale o 'Instalador de Aplicativo' pela Microsoft Store)." }
    foreach ($name in $missing) {
        $t = $tools[$name]
        Write-Host "Instalando $name (pode pedir permissão de administrador)..." -ForegroundColor Yellow
        $wargs = @("install", "--id", $t.Id, "-e", "--accept-package-agreements", "--accept-source-agreements", "--disable-interactivity")
        if ($t.Extra) { $wargs += $t.Extra }
        & winget @wargs
        RefreshPath
        $env:Path = "$env:ProgramFiles\LLVM\bin;$env:LOCALAPPDATA\Microsoft\WinGet\Links;$env:ProgramFiles\CMake\bin;" + $env:Path
        if (-not (& $t.Test)) { Fail "não foi possível instalar $name. Instale à mão e tente de novo." }
    }
}
$python = FindPython
Write-Host "OK: Visual Studio em $(FindVs); Python $python"

# ---------------------------------------------------------------- 2. sources
Step 2 "Baixando as bibliotecas (submódulos) e aplicando os patches"
if (Test-Path (Join-Path $root ".git")) {
    if ($ResetSubmodules) {
        # Only when the tool is not exactly "recorded commit + our patch": a reset rewrites the patched files,
        # and their new dates would make Ninja rebuild the recompiler on every update.
        foreach ($p in @(@{ Dir = "tools\XenonRecomp"; Patch = "patches\xenonrecomp.patch" }, @{ Dir = "tools\XenosRecomp"; Patch = "patches\xenosrecomp.patch" })) {
            if (-not (Test-Path (Join-Path $p.Dir ".git"))) { continue }
            $want = (git ls-tree HEAD $p.Dir.Replace('\', '/') 2>$null) -replace '^\S+\s+\S+\s+(\S+).*$', '$1'
            $have = git -C $p.Dir rev-parse HEAD 2>$null
            git -C $p.Dir apply --reverse --check --whitespace=nowarn (Join-Path $root $p.Patch) 2>$null
            $patched = $LASTEXITCODE -eq 0
            $extra = @(git -C $p.Dir status --porcelain --untracked-files=no 2>$null).Count
            $patchFiles = @(git -C $p.Dir apply --numstat (Join-Path $root $p.Patch) 2>$null).Count
            if ($want -and $want -eq $have -and $patched -and $extra -le $patchFiles) { Write-Host "$($p.Dir): já na versão certa"; continue }
            git -C $p.Dir reset --hard -q
        }
    }
    git -c advice.detachedHead=false submodule update --init --recursive
    Check "git submodule update"
} elseif (-not (Test-Path "tools\XenonRecomp\XenonRecomp")) {
    Fail "esta pasta não é um clone git e os submódulos não estão presentes."
}
foreach ($p in @(@{ Dir = "tools\XenonRecomp"; Patch = "patches\xenonrecomp.patch" }, @{ Dir = "tools\XenosRecomp"; Patch = "patches\xenosrecomp.patch" })) {
    $patch = Join-Path $root $p.Patch
    git -C $p.Dir apply --reverse --check --whitespace=nowarn $patch 2>$null
    if ($LASTEXITCODE -eq 0) { Write-Host "$($p.Patch): já aplicado"; continue }
    git -C $p.Dir apply --whitespace=nowarn $patch
    Check "aplicar $($p.Patch)"
    Write-Host "$($p.Patch): aplicado"
}

# ---------------------------------------------------------------- 3. FFmpeg (LGPL, XMA audio)
Step 3 "FFmpeg (áudio)"
$ffDir = Join-Path $root "tools\ffmpeg"
$ff = Get-ChildItem $ffDir -Directory -Filter "ffmpeg-*" -ErrorAction SilentlyContinue | Where-Object { Test-Path (Join-Path $_.FullName "lib\avcodec.lib") } | Select-Object -First 1
if ($ff) {
    Write-Host "já presente: $($ff.Name)"
} else {
    New-Item -ItemType Directory -Force $ffDir | Out-Null
    $rel = Invoke-RestMethod -Uri "https://api.github.com/repos/BtbN/FFmpeg-Builds/releases/latest" -Headers @{ "User-Agent" = "project-vestroia-setup" }
    # Same branch the game was tested with (n8.1); the newest one if that branch is gone.
    $assets = @($rel.assets | Where-Object { $_.name -match '^ffmpeg-n[\d.]+-latest-win64-lgpl-shared-[\d.]+\.zip$' } | Sort-Object name -Descending)
    $asset = $assets | Where-Object { $_.name -like "ffmpeg-n8.1-*" } | Select-Object -First 1
    if (-not $asset) { $asset = $assets | Select-Object -First 1 }
    if (-not $asset) { Fail "não achei o FFmpeg LGPL (win64 shared) em github.com/BtbN/FFmpeg-Builds." }
    Write-Host "baixando $($asset.name) ($([int]($asset.size / 1MB)) MB)..."
    $zip = Join-Path $ffDir "ffmpeg.zip"
    Invoke-WebRequest -Uri $asset.browser_download_url -OutFile $zip -UseBasicParsing
    Expand-Archive -Path $zip -DestinationPath $ffDir -Force
    $ff = Get-ChildItem $ffDir -Directory -Filter "ffmpeg-*" | Where-Object { Test-Path (Join-Path $_.FullName "lib\avcodec.lib") } | Select-Object -First 1
    if (-not $ff) { Fail "o FFmpeg baixado não tem lib\avcodec.lib." }
}

# ---------------------------------------------------------------- 4. recompilers
Step 4 "Compilando os recompiladores (XenonRecomp, XenosRecomp)"
$cfg = "-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl"
foreach ($t in @(@{ Src = "tools\XenonRecomp"; Target = "XenonRecomp" }, @{ Src = "tools\XenosRecomp"; Target = "XenosRecomp" }, @{ Src = "tools\xexdump"; Target = "xexdump" })) {
    $b = Join-Path $t.Src "build"
    DropMovedBuild (Join-Path $root $t.Src) (Join-Path $root $b)
    if (-not (Test-Path (Join-Path $b "build.ninja"))) { InVs "cmake -S `"$($t.Src)`" -B `"$b`" $cfg" "configurar $($t.Target)" }
    InVs "ninja -C `"$b`" $($t.Target)" "compilar $($t.Target)"
}
$xenonRecomp = Join-Path $root "tools\XenonRecomp\build\XenonRecomp\XenonRecomp.exe"
$xenosRecomp = Join-Path $root "tools\XenosRecomp\build\XenosRecomp\XenosRecomp.exe"
$xexdump = Join-Path $root "tools\xexdump\build\xexdump.exe"

# ---------------------------------------------------------------- 5. game files
Step 5 "Conferindo os arquivos do jogo"
$gameLink = Join-Path $root "game"
if ($GameDir) {
    $GameDir = (Resolve-Path $GameDir).Path.TrimEnd('\')
    if ($GameDir -ne $gameLink) {
        $item = Get-Item $gameLink -Force -ErrorAction SilentlyContinue
        if ($item -and $item.LinkType -eq "Junction") { $item.Delete() }
        elseif ($item) { Fail "$gameLink já existe e não é um link; apague ou use -GameDir `"$gameLink`"." }
        New-Item -ItemType Junction -Path $gameLink -Target $GameDir | Out-Null
        Write-Host "game -> $GameDir"
    }
}
$xex = Join-Path $gameLink "default.xex"
if (-not (Test-Path $xex)) { Fail "game\default.xex não encontrado: instale o jogo pela ISO no launcher primeiro." }
$xexHash = (Get-FileHash $xex -Algorithm SHA256).Hash
if ($xexHash -ne $expectedXex) { Fail "o default.xex não é o de Bakugan: Battle Brawlers (USA) ($xexHash)." }
Write-Host "default.xex OK (versão americana)"

# ---------------------------------------------------------------- 6. recompiled code
Step 6 "Recompilando o código do jogo (XenonRecomp)"
# Stamp: line 1 = hash of the inputs, line 2 = commit of the recompiler. A stamp from before line 2
# existed is taken as made by the current recompiler (and completed).
function StampOk($file, $hash, $rev) {
    if ($Force -or -not (Test-Path $file)) { return $false }
    $lines = @(Get-Content $file | ForEach-Object { $_.Trim() } | Where-Object { $_ })
    if ($lines.Count -lt 1 -or $lines[0] -ne $hash) { return $false }
    if ($lines.Count -lt 2) { Set-Content $file @($hash, $rev) -Encoding ASCII; return $true }
    return $lines[1] -eq $rev
}
$summary = @()
$ppcStamp = Join-Path $root "ppc\.vestroia_stamp"
$ppcWant = HashOf @("config\bakugan.toml", "config\switch_tables.toml", "patches\xenonrecomp.patch", $xex)
$xenonRev = "$(git -C tools\XenonRecomp rev-parse HEAD 2>$null)".Trim()
if (StampOk $ppcStamp $ppcWant $xenonRev) {
    Write-Host "ppc\ já está atualizado"
    $summary += "codigo do jogo (ppc): sem mudancas, reaproveitado"
} else {
    # Generated next to the previous output; files that come out identical keep their old date, so Ninja
    # recompiles only the ones that really changed.
    $prev = Join-Path $root "ppc.prev"
    if (Test-Path $prev) { Remove-Item $prev -Recurse -Force }
    if (Test-Path "ppc") { Rename-Item "ppc" "ppc.prev" }
    New-Item -ItemType Directory "ppc" | Out-Null
    & $xenonRecomp "config\bakugan.toml" "tools\XenonRecomp\XenonUtils\ppc_context.h" | Select-String -Pattern "Unrecognized|outside function|error" -SimpleMatch:$false | Select-Object -First 20 | ForEach-Object { Write-Host $_.Line -ForegroundColor Yellow }
    if (-not (Test-Path "ppc\ppc_func_mapping.cpp")) { Fail "XenonRecomp não gerou ppc\ppc_func_mapping.cpp." }
    $files = @(Get-ChildItem "ppc" -File)
    $same = 0
    if (Test-Path $prev) {
        foreach ($f in $files) {
            $old = Get-Item (Join-Path $prev $f.Name) -ErrorAction SilentlyContinue
            if ($old -and $old.Length -eq $f.Length -and (Get-FileHash $old.FullName).Hash -eq (Get-FileHash $f.FullName).Hash) {
                $f.LastWriteTimeUtc = $old.LastWriteTimeUtc
                $same++
            }
        }
        Remove-Item $prev -Recurse -Force
    }
    Set-Content $ppcStamp @($ppcWant, $xenonRev) -Encoding ASCII
    $changed = $files.Count - $same
    Write-Host ("ppc\: {0} arquivos, {1} mudaram" -f $files.Count, $changed)
    $summary += "codigo do jogo (ppc): gerado de novo, $changed de $($files.Count) arquivos mudaram"
}

# ---------------------------------------------------------------- 7. shaders
Step 7 "Traduzindo os shaders (XenosRecomp)"
$shStamp = Join-Path $root "shaders_pc\.vestroia_stamp"
$shWant = HashOf @("patches\xenosrecomp.patch", $xex)
$xenosRev = "$(git -C tools\XenosRecomp rev-parse HEAD 2>$null)".Trim()
if ((Test-Path "shaders_pc\hlsl") -and (StampOk $shStamp $shWant $xenosRev)) {
    Write-Host "shaders_pc\ já está atualizado"
    $summary += "shaders: sem mudancas, reaproveitados"
} else {
    & $xexdump $xex "config\image.bin" | Out-Null
    if (-not (Test-Path "config\image.bin")) { Fail "xexdump não gerou config\image.bin." }
    $shInput = Join-Path $root "build\shader_input"
    if (Test-Path $shInput) { Remove-Item $shInput -Recurse -Force }
    New-Item -ItemType Directory -Force $shInput | Out-Null
    Copy-Item "config\image.bin" $shInput
    Copy-Item (Join-Path $gameLink "media\shaders\*.par") $shInput
    if (Test-Path "shaders_pc") { Remove-Item "shaders_pc" -Recurse -Force }
    New-Item -ItemType Directory "shaders_pc\hlsl" -Force | Out-Null
    $common = Join-Path $root "tools\XenosRecomp\XenosRecomp\shader_common.h"
    $env:XENOS_DUMP_HLSL = Join-Path $root "shaders_pc\hlsl"
    Push-Location "shaders_pc"
    try { & $xenosRecomp $shInput (Join-Path $root "shaders_pc\shader_cache.cpp") $common | Select-Object -Last 3 | ForEach-Object { Write-Host $_ } }
    finally { Pop-Location; Remove-Item Env:XENOS_DUMP_HLSL }
    Copy-Item $common "shaders_pc\shader_common.h"
    $count = (Get-ChildItem "shaders_pc\hlsl" -File -Filter "*.hlsl").Count
    if ($count -lt 1000) { Fail "XenosRecomp gerou só $count shaders (esperado ~1900)." }
    Set-Content $shStamp @($shWant, $xenosRev) -Encoding ASCII
    Write-Host "shaders_pc\hlsl: $count shaders"
    $summary += "shaders: traduzidos de novo ($count)"
}

# ---------------------------------------------------------------- 8. build + deploy
Step 8 "Compilando o jogo (Bakugan.exe) - a parte mais demorada"
DropMovedBuild $root (Join-Path $root "build")
InVs "`"$root\build.cmd`" Bakugan" "compilar o jogo"
$bin = Join-Path $root "build"
if ($Deploy) {
    $Deploy = (Resolve-Path $Deploy).Path
    Write-Host "copiando para $Deploy"
    $files = @("Bakugan.exe", "Bakugan.pdb", "dxcompiler.dll", "dxil.dll")
    $files += (Get-ChildItem $bin -Filter "avcodec-*.dll").Name
    $files += (Get-ChildItem $bin -Filter "avutil-*.dll").Name
    $files += (Get-ChildItem $bin -Filter "swresample-*.dll").Name
    foreach ($f in $files) { Copy-Item (Join-Path $bin $f) $Deploy -Force }
    # Mirror: only new or changed shaders are copied, removed ones are deleted.
    $sh = Join-Path $Deploy "shaders_pc"
    New-Item -ItemType Directory -Force $sh | Out-Null
    Copy-Item "shaders_pc\shader_common.h" $sh -Force
    robocopy (Join-Path $root "shaders_pc\hlsl") (Join-Path $sh "hlsl") /MIR /NJH /NJS /NFL /NDL /NP /R:2 /W:1 | Out-Null
    if ($LASTEXITCODE -ge 8) { Fail "copiar os shaders para $sh falhou (robocopy $LASTEXITCODE)." }
    $global:LASTEXITCODE = 0
    @("commit: $(git rev-parse HEAD 2>$null)", "built: $(Get-Date -Format 'yyyy-MM-dd HH:mm')") | Set-Content (Join-Path $Deploy "game_build.txt") -Encoding ASCII
}
$mins = [int]((Get-Date) - $started).TotalMinutes
Write-Host ""
foreach ($line in $summary) { Write-Host "  $line" }
Write-Host "##DONE Jogo compilado em $mins min." -ForegroundColor Green
if (-not $NoPause) { Start-Sleep -Seconds 3 }
exit 0
