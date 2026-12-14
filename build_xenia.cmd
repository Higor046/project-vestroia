@echo off
rem Build WITH the Xenia GPU module (comparison/fallback) in build_xenia\ - the normal build\ stays
rem Xenia-free. Run the result with build_xenia\run_xenia.cmd (or BAKUGAN_RENDERER=xenia).
setlocal
set "PATH=C:\Program Files\LLVM\bin;%LOCALAPPDATA%\Microsoft\WinGet\Links;C:\Program Files (x86)\Microsoft Visual Studio\Installer;%PATH%"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist build_xenia\build.ninja (
    cmake -S . -B build_xenia -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DBAKUGAN_WITH_XENIA=ON || exit /b 1
)
ninja -C build_xenia %*
