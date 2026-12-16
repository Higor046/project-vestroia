// Saves and achievements in the player's Google Drive (docs\PIPELINE.md, "Saves no Google Drive").
// In the Drive, folder "Project Vestroia": saves\<date>_<pc>_<rev>.zip, a new file for every version (the last 10
// are kept), and conquistas\<pc>.tsv, one list per PC. Files are found by their appProperties, which only this
// program sees, so the player may move or rename them.
// On this PC, userdata\cloud: state.txt (the version both sides last had), backup\ (saves that were replaced),
// log.txt (no account or token in it).
// cloud_logic.h decides; here is the work. Nothing is changed on this PC while the game is open.
#pragma once
#include "cloud_logic.h"

#include <filesystem>
#include <string>
#include <vector>

namespace vestroia::cloud
{
    namespace fs = std::filesystem;

    struct Version // one of the saves the player chooses from
    {
        bool local = false;
        std::string rev; // Drive
        std::string pc;
        int64_t time = 0;
    };

    enum class Result
    {
        None, // not synced since the launcher opened
        Ok,
        Offline,
        SignedOut,   // not signed in, or the permission was taken back
        Question,    // `versions` and `why`
        GameRunning, // later
        NoGame,      // game files not installed yet
        Cancelled,
        Failed // `error`
    };

    struct Status
    {
        bool working = false;
        Result result = Result::None;
        std::string error;
        Why why = Why::None;
        std::vector<Version> versions;
        bool downloaded = false; // the save here was replaced by the Drive's
        bool uploaded = false;
        int achievements = 0;  // added here from other PCs
        uint64_t finished = 0; // counts finished syncs
    };

    struct Choice
    {
        bool made = false;
        bool local = false;
        std::string rev;                // the Drive version to use when !local
        std::vector<std::string> shown; // Drive versions of the question; if they changed since, it asks again
    };

    // `root` holds userdata\ (the game's folder).
    void SyncAsync(const fs::path& root, const Choice& choice = {});
    Status Sync(const fs::path& root, const Choice& choice = {}); // same, waits
    Status Get();
    // Stops as soon as possible; after this returns, the running sync changes nothing on this PC.
    void Cancel();
    int64_t LastSync(const fs::path& root); // unix time, 0 = never

    bool Auto(); // settings.ini [cloud] auto
    void SetAuto(bool on);

    struct Backup
    {
        fs::path file;
        std::string pc;
        int64_t time = 0;  // of the save
        int64_t saved = 0; // when the copy was made
        std::string hash;  // of the content
    };
    std::vector<Backup> Backups(const fs::path& root); // newest first
    // Puts a copy back (the current save becomes a copy); the next sync sends it.
    bool Restore(const fs::path& root, const fs::path& file, std::string& error);

    // Held while files here are replaced and while the game is being started, so one never happens during the other.
    class SwapLock
    {
    public:
        SwapLock();
        ~SwapLock();
        SwapLock(const SwapLock&) = delete;
        SwapLock& operator=(const SwapLock&) = delete;
        bool held = false;

    private:
        void* m_mutex = nullptr;
    };

    // After the game was started: a copy of the launcher with no window waits for it to close, then syncs.
    void StartHelper(const fs::path& root, unsigned long gamePid);
    // --cloud-after-game <pid> <root>                        the helper
    // --cloud-sync <root> <out.txt> [local | remote | <rev>]  one sync, result in out.txt (tests)
    // False: not one of ours.
    bool CommandLine(int argc, wchar_t** argv, int& code);
}
