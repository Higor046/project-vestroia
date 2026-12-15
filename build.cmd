@echo off
rem Build helper: sets up MSVC x64 env + LLVM/Ninja paths, then configures/builds with clang-cl.
rem usage: build.cmd [ninja targets/args...]
setlocal
call "%~dp0tools\scripts\vsenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist build\build.ninja (
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl || exit /b 1
)
ninja -C build %*