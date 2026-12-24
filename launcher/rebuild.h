// Game build on the player's PC: the game executable is never downloaded (it is recompiled code of the
// game). The launcher clones the source next to itself (<launcher>\source), and tools\scripts\setup.ps1
// regenerates ppc\ and shaders_pc\ from the player's own game\ folder, compiles Bakugan.exe and copies it,
// its DLLs and shaders_pc\ next to the launcher (game_build.txt records the commit).
// The first run installs the build tools with winget (Visual Studio Build Tools C++, LLVM, CMake, Ninja,
// Python, Git). Everything runs in a visible PowerShell window so the player sees the progress.
// Source checkout (launcher in <repo>\build*\): setup.ps1 of that checkout, no copy.
// Update of a game already compiled here: Analyze compares the commit the game was compiled from
// (game_build.txt) with the launcher's commit in <launcher>\source (git diff, after a fetch when needed)
// and sorts the changed files by what they rebuild. An update that does not touch the game (launcher,
// documentation, test scripts) rebuilds nothing: MarkCurrent moves game_build.txt to the new commit.
// Otherwise setup.ps1 redoes only the parts whose inputs changed (ppc\ and shaders_pc\ stamps; Ninja
// recompiles only the changed files, and unchanged ppc\ files keep their date).
#pragma once
#include <functional>
#include <string>
#include <vector>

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
    // The same build with no window (RecompLauncher's setup step, recomp.h): every output line goes to `line` (UTF-8),
    // including setup.ps1's "##STEP n/total", "##FAIL" and "##DONE"; waits and returns the exit code. installTools =
    // false: a missing build tool is an error instead of a winget install.
    int RunHidden(bool installTools, const std::function<void(const std::string&)>& line);

    // "built:" line of game_build.txt (date and time of the last compilation here), "" if unknown.
    std::string GameBuilt();

    struct Plan
    {
        enum class Status { Idle, Checking, Ready, Failed } status = Status::Idle;
        std::string from, to;             // commit compiled here, launcher's commit
        int commits = -1;                 // commits between them (-1: unknown)
        std::vector<std::string> titles;  // their titles, newest first (up to 8)
        int engineFiles = 0;              // runtime, app, common, CMake...: Bakugan.exe recompiles only these
        bool code = false;                // config / XenonRecomp: ppc\ regenerated (only changed files recompile)
        bool shaders = false;             // XenosRecomp / xexdump: shaders_pc\ translated again
        int otherFiles = 0;               // launcher, docs, scripts: nothing to rebuild
        std::string error;                // Status::Failed
        bool NeedsBuild() const { return code || shaders || engineFiles > 0; }
    };
    // Starts the comparison on a background thread (no-op while one runs). allowFetch = false: only the
    // commits already in <launcher>\source are used (update checks turned off).
    void AnalyzeAsync(bool allowFetch);
    Plan GetPlan();
    Plan AnalyzeNow(bool allowFetch); // same, on this thread
    // The update does not touch the game: game_build.txt gets the launcher's commit, no build.
    bool MarkCurrent(std::string& error);
}
