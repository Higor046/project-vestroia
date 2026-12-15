@echo off
rem (Re)configures the build directory with clang-cl + Ninja (MSVC x64 environment).
setlocal
call "%~dp0tools\scripts\vsenv.cmd" || exit /b 1
cd /d "%~dp0"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl %*