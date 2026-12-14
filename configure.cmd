@echo off
rem (Re)configures the build directory with clang-cl + Ninja (MSVC x64 environment).
setlocal
set "PATH=C:\Program Files\LLVM\bin;%LOCALAPPDATA%\Microsoft\WinGet\Links;C:\Program Files (x86)\Microsoft Visual Studio\Installer;%PATH%"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl %*
