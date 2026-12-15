@echo off
rem MSVC x64 environment + LLVM/Ninja/CMake on PATH, for any Visual Studio / Build Tools with the C++ tools.
rem usage (from another .cmd): call "%~dp0tools\scripts\vsenv.cmd" || exit /b 1
set "PATH=%ProgramFiles%\LLVM\bin;%LOCALAPPDATA%\Microsoft\WinGet\Links;%ProgramFiles%\CMake\bin;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
if defined VSCMD_VER if "%VSCMD_ARG_TGT_ARCH%"=="x64" exit /b 0
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSDIR="
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
)
if not defined VSDIR (
    echo ERRO: Visual Studio / Build Tools com C++ ^(MSVC x64^) nao encontrado.
    exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%ProgramFiles%\LLVM\bin;%PATH%"
exit /b 0
