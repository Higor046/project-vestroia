# Builds the player package: dist\ProjectVestroia_<version>\ (+ .zip) with the launcher, the game, its DLLs,
# symbols (crash logs show function names), the runtime shader sources, the player readmes and the
# third-party notices. Never includes game files: players extract their own ISO on first run.
#
#   package.ps1 [-Version text] [-Build] [-NoZip]
param(
    [string]$Version = (Get-Date -Format "yyyy-MM-dd"),
    [switch]$Build,
    [switch]$NoZip
)
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$bin = Join-Path $root "build"

if ($Build) {
    & cmd /c "`"$root\build.cmd`" 2>&1" | Select-String -Pattern "error:|FAILED|Linking" | ForEach-Object { $_.Line }
    if ($LASTEXITCODE) { throw "build failed" }
}
if (Get-Process | Where-Object { $_.Path -in @((Join-Path $bin "Bakugan.exe"), (Join-Path $bin "ProjectVestroia.exe")) }) { throw "Bakugan.exe or ProjectVestroia.exe is running; close it first." }

$name = "ProjectVestroia_$Version"
$dist = Join-Path $root "dist"
$out = Join-Path $dist $name
if (Test-Path $out) { Remove-Item $out -Recurse -Force }
New-Item -ItemType Directory -Force $out | Out-Null

# Executable, symbols and DLLs.
$files = @("ProjectVestroia.exe", "ProjectVestroia.pdb", "Bakugan.exe", "Bakugan.pdb", "dxcompiler.dll", "dxil.dll")
$files += (Get-ChildItem $bin -Filter "avcodec-*.dll").Name
$files += (Get-ChildItem $bin -Filter "avutil-*.dll").Name
$files += (Get-ChildItem $bin -Filter "swresample-*.dll").Name
foreach ($f in $files) { Copy-Item (Join-Path $bin $f) $out }

# Runtime shader sources (translated at runtime by the native renderer).
New-Item -ItemType Directory -Force (Join-Path $out "shaders_pc") | Out-Null
Copy-Item (Join-Path $root "shaders_pc\shader_common.h") (Join-Path $out "shaders_pc")
Copy-Item (Join-Path $root "shaders_pc\hlsl") (Join-Path $out "shaders_pc\hlsl") -Recurse

# Player docs.
Copy-Item (Join-Path $root "docs\player\LEIA-ME.txt") $out
Copy-Item (Join-Path $root "docs\player\README.txt") $out
Copy-Item (Join-Path $root "LICENSE") (Join-Path $out "LICENSE.txt")

# Third-party notices, from the license files in the tree.
$ffmpeg = (Get-ChildItem (Join-Path $root "tools\ffmpeg") -Directory | Select-Object -First 1).FullName
$sections = @(
    @{ Title = "XenonRecomp (PowerPC recompiler; generated code support headers)"; File = "tools\XenonRecomp\LICENSE.md" },
    @{ Title = "XenosRecomp (Xenos shader translator)"; File = "tools\XenosRecomp\LICENSE.md" },
    @{ Title = "xxHash"; File = "tools\XenosRecomp\thirdparty\xxHash\LICENSE" },
    @{ Title = "{fmt}"; File = "tools\XenosRecomp\thirdparty\fmt\LICENSE" },
    @{ Title = "Dear ImGui (launcher and in-game menu UI)"; File = "third_party\imgui\LICENSE.txt" },
    @{ Title = "miniz (bug report zip)"; File = "third_party\miniz\LICENSE" },
    @{ Title = "SDL3 (controllers: Xbox, DualShock 4, DualSense...)"; File = "third_party\SDL\LICENSE.txt" },
    @{ Title = "AMD FidelityFX Super Resolution 1 (image scaling)"; File = "third_party\fsr1\LICENSE.txt" },
    @{ Title = "SMAA: Enhanced Subpixel Morphological Antialiasing (3D scene anti-aliasing)"; File = "third_party\smaa\LICENSE.txt" }
)
$text = @"
THIRD-PARTY NOTICES - Project Vestroia (Bakugan: Battle Brawlers PC recompilation)
================================================================

FFmpeg (avcodec, avutil, swresample DLLs) - XMA audio decoding
  Licensed under the GNU Lesser General Public License version 3 or later (LGPL v3+).
  These are unmodified shared libraries from the build "$(Split-Path $ffmpeg -Leaf)"
  (https://github.com/BtbN/FFmpeg-Builds). Source code: https://ffmpeg.org/download.html
  You may replace the DLLs with your own compatible build.

DirectX Shader Compiler (dxcompiler.dll, dxil.dll) - Microsoft
  https://github.com/microsoft/DirectXShaderCompiler - University of Illinois/NCSA Open Source
  License; dxil.dll is redistributed under Microsoft's DXC redistribution terms (see the repository).

Xenia (https://github.com/xenia-project/xenia) - BSD 3-Clause License, Copyright Ben Vanik and
  contributors. Parts of the texture layout / tiling logic of the native renderer are derived
  from Xenia's GPU code.

"@
foreach ($s in $sections) {
    $text += "`r`n" + ("-" * 78) + "`r`n" + $s.Title + "`r`n" + ("-" * 78) + "`r`n"
    $text += (Get-Content -Raw (Join-Path $root $s.File)) + "`r`n"
}
$text += "`r`n" + ("-" * 78) + "`r`nFFmpeg license text`r`n" + ("-" * 78) + "`r`n" + (Get-Content -Raw (Join-Path $ffmpeg "LICENSE.txt"))
Set-Content -Path (Join-Path $out "THIRD-PARTY-NOTICES.txt") -Value $text -Encoding UTF8

# Version stamp: matches a player's log ("build: <date>") to this package.
$exe = Get-Item (Join-Path $out "Bakugan.exe")
@(
    "package: $name",
    "commit: $(git -C $root rev-parse HEAD 2>$null)",
    "exe built: $($exe.LastWriteTime.ToString('yyyy-MM-dd HH:mm'))",
    "exe sha256: $((Get-FileHash $exe.FullName).Hash)"
) | Set-Content -Path (Join-Path $out "VERSION.txt") -Encoding ASCII

# Safety: nothing from the game disc, no saves, no caches.
$bad = Get-ChildItem $out -Recurse -File | Where-Object {
    $_.Extension -in @(".xex", ".iso", ".arc", ".past", ".bin") -or $_.FullName -match '\\(game|userdata|cache|logs)\\'
}
if ($bad) { throw "package contains files that must not be shipped: $($bad.FullName -join ', ')" }

$size = (Get-ChildItem $out -Recurse -File | Measure-Object Length -Sum).Sum / 1MB
"package: $out ({0:N0} MB, {1} files)" -f $size, (Get-ChildItem $out -Recurse -File).Count
if (-not $NoZip) {
    $zip = Join-Path $dist "$name.zip"
    if (Test-Path $zip) { Remove-Item $zip -Force }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [IO.Compression.ZipFile]::CreateFromDirectory($out, $zip, [IO.Compression.CompressionLevel]::Optimal, $true)
    "zip: $zip ({0:N0} MB)" -f ((Get-Item $zip).Length / 1MB)
}
