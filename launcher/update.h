// Update check: compares the commit this launcher was built from (vestroia::BuildCommit) with the newest
// commit of main on GitHub.
//  - Source checkout (launcher built in <repo>\build*\): `git fetch origin main` with the git login of
//    this PC (the repository is private), then the missing commits and their titles. "Update now" runs
//    tools\scripts\update.ps1: waits for the launcher to close, pulls, builds, reopens the launcher.
//  - Package (no checkout): the rolling GitHub release `launcher-latest` (built by
//    .github/workflows/launcher.yml on every push) has version.txt ("commit <sha>", "sha256 <hex>") and
//    ProjectVestroia.exe. A different commit = update; Install() downloads the exe, checks the SHA-256,
//    swaps it for the running one (the old file becomes ProjectVestroia.exe.old, deleted next start)
//    and the launcher restarts itself.
// Nothing here ever asks for a password: git runs with prompts disabled and no window.
// Started by RecompLauncher (recomp::Active): no check and no self-update, it installs every release itself.
// Test: VESTROIA_UPDATE_TEST_COMMIT=<older commit> makes the launcher believe it was built from it.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace vestroia::update
{
    enum class State { Idle, Checking, UpToDate, Available, Failed, Installing, Installed };
    struct Status
    {
        State state = State::Idle;
        std::string remote;               // newest commit on GitHub (short)
        int behind = -1;                  // commits this build is missing (-1: unknown)
        std::vector<std::string> changes; // their titles, newest first (source checkout only)
        std::string error;                // State::Failed
        uint64_t finishedAt = 0;          // GetTickCount64() when the last check ended (0: never)
        std::string sha256;               // package: SHA-256 of the new ProjectVestroia.exe (uppercase hex)
    };

    // git with no window and no password prompt (stdout + stderr in `out`); also used by rebuild.cpp.
    int Git(const std::filesystem::path& cwd, const std::wstring& args, std::string& out, unsigned long timeoutMs);
    // Non-empty trimmed lines of a git output.
    std::vector<std::string> SplitLines(const std::string& s);
    // Source checkout this launcher was built in, empty for a package.
    std::filesystem::path RepoRoot();
    // Source checkout, this launcher in another build folder than <repo>\build\ (build_launcher\ = launcher only, no
    // Bakugan.exe): the launcher in build\, the one update.ps1 and build.cmd keep current. Empty otherwise. Updating from
    // here would rebuild build\ and leave this one old, so the launcher sends the player there instead.
    std::filesystem::path MainLauncher();
    // Starts a check on a background thread (no-op while one is running).
    void CheckAsync();
    Status Get();
    // Source checkout: starts tools\scripts\update.ps1 in its own console; the caller then quits.
    bool StartUpdate(std::string& error);
    // Package: downloads and swaps ProjectVestroia.exe on a background thread (State::Installing, then
    // Installed or Failed). After Installed, Restart() starts the new launcher; the caller then quits.
    void InstallAsync();
    bool Restart();
    // Launcher start: removes ProjectVestroia.exe.old left by an update; waits for `--wait-pid <pid>`.
    // Returns the commit just installed (`--updated-to`), so the automatic update never loops on it.
    std::string Startup(int argc, wchar_t** argv);
}
