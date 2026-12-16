// Where the game lives: everything (game\, saves, source, compiled game) stays in one folder, the launcher's.
// Choosing another disk therefore means running the launcher from there:
//  - nothing installed yet: CopyLauncher puts the launcher (and settings.ini) in the chosen folder and
//    StartAt reopens it there, which then extracts the ISO (--install-iso);
//  - already installed: CopyAsync copies the known items of the install (never the whole folder, which may be
//    Downloads) into a staging folder of the destination, renames them into place at the end and leaves the
//    old copy alone.
// The old settings.ini remembers the new place ([launcher] moved_to), so opening the old launcher goes there.
#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

struct HWND__;

namespace vestroia::relocate
{
    namespace fs = std::filesystem;

    // Extracted game (3.2 GB) + source and compiled files (~2 GB), rounded up.
    constexpr uint64_t kInstallBytes = 6ull << 30;

    struct Volume
    {
        fs::path root;            // "D:\"
        std::string label;        // UTF-8, may be empty
        std::string fileSystem;   // "NTFS", "exFAT"...
        uint64_t freeBytes = 0;
        bool usable = false;      // NTFS / ReFS: setup.ps1 needs folder links (junctions)
    };
    // Fixed and removable disks with a file system.
    std::vector<Volume> Volumes();
    // Disk that holds `path` (which may not exist yet).
    Volume VolumeOf(const fs::path& path);
    // Folder picker; an existing non-empty folder gets \ProjectVestroia appended. False if cancelled.
    bool PickFolder(HWND__* owner, fs::path& folder);

    // A game, saves or a compiled game are already there.
    bool HasInstall(const fs::path& folder);
    bool SameFolder(const fs::path& a, const fs::path& b);
    // Usable disk, enough space, writable and not inside the current install. Creates the folder.
    bool Prepare(const fs::path& folder, uint64_t needBytes, std::string& error);

    bool CopyLauncher(const fs::path& folder, std::string& error);

    struct Progress
    {
        std::atomic<int> state{ 0 }; // 0 idle, 1 running, 2 done, 3 failed
        std::atomic<bool> cancel{ false };
        std::atomic<uint64_t> done{ 0 }, total{ 0 };
        std::mutex mutex;
        std::string current, error;  // guarded by mutex
        fs::path target;
    };
    Progress& Job();
    inline bool Running() { return Job().state == 1; }
    // `root` holds game\, userdata\ and logs\ (usually the launcher's folder).
    void CopyAsync(const fs::path& root, const fs::path& folder);

    // Remembers the new place and starts the launcher there (it waits for this one to close).
    bool StartAt(const fs::path& folder, const std::wstring& args, std::string& error);
    // Launcher start: if this install moved and the new one exists, opens it and returns true.
    bool ForwardToMoved();
}
