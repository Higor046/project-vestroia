// Project Vestroia - code shared by the game (Bakugan.exe) and the launcher (ProjectVestroia.exe):
// game-file discovery, ISO extraction, version check, settings.ini, bug-report zip, UI language.
#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace vestroia
{
    namespace fs = std::filesystem;

    // ---- language: settings.ini [general] language = 0 auto (PT-BR if the Windows display language
    // or the regional format is Portuguese), 1 Portuguese, 2 English ----
    bool Portuguese();
    void SetLanguage(int language);
    inline const char* T(const char* pt, const char* en) { return Portuguese() ? pt : en; }
    inline const wchar_t* T(const wchar_t* pt, const wchar_t* en) { return Portuguese() ? pt : en; }
    std::wstring Widen(const std::string& utf8);
    std::string Narrow(const std::wstring& wide);

    // ---- layout ----
    fs::path ExeDir();
    // The "root" holds game\, userdata\, logs\ and bakugan.log: the first of the working directory,
    // the executable's folder and its parent that has game\default.xex. Empty if none.
    fs::path FindGameRoot();
    // Where a fresh install goes (next to the executables).
    inline fs::path InstallRoot() { return ExeDir(); }
    // True when `dir` is a temporary folder that something else cleans up (%TEMP%, Windows\SystemTemp,
    // a browser's "scoped_dir" for downloads opened straight from the browser, a zip opened in Explorer).
    // Installing there loses game\ and the saves when that folder is emptied.
    bool InTempFolder(const fs::path& dir);

    // ---- version ----
    // SHA-256 of the default.xex this build was recompiled from (Bakugan: Battle Brawlers, USA).
    constexpr const char* kExpectedXexSha256 = "7F47FF62B744239FB3C1B98BB9CA26AB38B3D33CD148BBA6D14C03739F7AB29B";
    std::string Sha256File(const fs::path& path); // uppercase hex, empty on error
    // Git commit (40 hex) and its date (YYYY-MM-DD) these executables were built from; "" if unknown.
    const char* BuildCommit();
    const char* BuildCommitDate();
    constexpr const char* kRepoUrl = "https://github.com/Higor046/project-vestroia";

    // ---- ISO (XDVDFS) extraction ----
    struct ExtractProgress
    {
        std::atomic<uint64_t> done{ 0 }, total{ 0 };
        std::atomic<bool> cancel{ false };
        std::mutex mutex;
        std::string current; // file being written (guarded by mutex)
    };
    // Extracts every file of the image into `out` (created). `progress` may be null.
    bool ExtractIso(const fs::path& iso, const fs::path& out, ExtractProgress* progress, std::string& error);
    // Full install: extracts into <root>\game.partial, then renames to <root>\game.
    bool InstallFromIso(const fs::path& iso, const fs::path& root, ExtractProgress* progress, std::string& error);
    // Last part of an install: <root>\game.partial (complete) becomes <root>\game; the old one goes only once it is in place.
    bool PromoteGameFolder(const fs::path& root, std::string& error);

    // ---- settings.ini (next to the executables) ----
    struct Settings
    {
        bool fullscreen = false;
        bool vsync = false;
        float windowScale = 1.0f; // windowed size = 1280x720 * scale
        int volume = 100;         // 0..100, master
        bool followFps = true;    // audio follows the video frame rate
        bool closeOnPlay = true;  // launcher closes when the game starts
        bool checkUpdates = true; // launcher looks for a newer version on GitHub
        bool autoUpdate = true;   // source checkout: install a new version by itself (game closed)
        int language = 0;         // 0 auto, 1 Portuguese, 2 English
        int theme = 2;            // launcher and in-game menu: 0 auto (the Windows app theme), 1 light, 2 dark
        int icons = 0;            // button icons: 0 auto (what is in use), 1 Xbox, 2 PlayStation, 3 keyboard and mouse
        bool mergePads = true;    // every controller drives player 1 (no double input with DS4Windows)
        // [graphics] (runtime/gpu: presenter/postfx, renderer)
        int upscaler = 1;         // game frame -> window: 0 bilinear, 1 FSR 1 (EASU + RCAS)
        int sharpness = 60;       // FSR 1 sharpening, 0..100
        int aa = 0;               // 3D scene anti-aliasing: 0 off, 1 FXAA, 2 SMAA
        int anisotropy = 8;       // texture filtering: 1 (off), 2, 4, 8, 16
        int renderScale = 100;    // internal resolution in percent: 100, 150, 200, 300, 400
        int fpsTarget = 30;       // 30 (the game's own), 60 or 120 by interpolation (game logic stays at 30)
        int preset = 4;           // 0 low, 1 medium, 2 high, 3 ultra, 4 custom
        bool fpsCounter = false;  // frame rate overlay (game / screen), F3 in game
        bool hdTextures = true;   // HD pictures from the "hd" folder next to the game, when it exists
        // [game] (achievements.h)
        int achievementLanguage = 0;  // 0 auto, 1 PT, 2 EN, 3 DE, 4 FR, 5 ES, 6 IT
        bool achievementPopup = true; // notice on screen when one is unlocked
        int subtitles = 2;            // opening and cutscenes: 0 off, 1 small, 2 medium, 3 large
        // [mods] active (common/mods.h): folders of mods\ that are on, in priority order (the last one wins)
        std::vector<std::wstring> mods;
    };
    fs::path SettingsPath();
    Settings LoadSettings();
    // Graphics quality presets (launcher and in-game menu): 0 low, 1 medium, 2 high, 3 ultra; 4 = custom
    // (leaves the options alone). Sets image scaling, sharpness, anti-aliasing, anisotropy and internal
    // resolution; 60 fps, VSync and fullscreen stay the player's choice.
    void ApplyGraphicsPreset(Settings& s, int preset);
    const char* GraphicsPresetName(int preset); // translated
    void SaveSettings(const Settings& s);
    // Settings::theme resolved: true = dark.
    bool DarkTheme(int theme);

    // ---- bug report ----
    struct ReportResult { fs::path zip; std::string error; int files = 0; };
    // Zip on the Desktop with the newest log of `root` (+ its .dmp), VERSION.txt, settings.ini, the
    // player's description and, optionally, userdata\ (saves).
    ReportResult BuildReport(const fs::path& root, const std::string& description, bool includeSaves);
}
