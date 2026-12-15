// Game build on the player's PC: the game executable is never downloaded (it is recompiled code of the
// game). The launcher clones the source next to itself (<launcher>\source), and tools\scripts\setup.ps1
// regenerates ppc\ and shaders_pc\ from the player's own game\ folder, compiles Bakugan.exe and copies it,
// its DLLs and shaders_pc\ next to the launcher (game_build.txt records the commit).
// The first run installs the build tools with winget (Visual Studio Build Tools C++, LLVM, CMake, Ninja,
// Python, Git). Everything runs in a visible PowerShell window so the player sees the progress.
// Source checkout (launcher in <repo>\build*\): setup.ps1 of that checkout, no copy.
#pragma once
#include <string>

namespace vestroia::rebuild
{
    enum class State { Idle, Running, Done, Failed };

    // Bakugan.exe, dxcompiler.dll and shaders_pc\ next to the launcher.
    bool GamePresent();
    // Commit the game next to the launcher was built from (game_build.txt), "" if unknown.
    std::string GameCommit();
    // True once <launcher>\source exists (the player built the game here at least once).
    bool HasSource();
    // Starts the build window; false + error if it could not start.
    bool Start(std::string& error);
    State Poll(int* exitCode = nullptr);
}
