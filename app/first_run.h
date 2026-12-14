// Player-facing setup and error reporting (app/first_run.cpp).
#pragma once
#include <filesystem>

namespace app
{
    // `game` must contain default.xex; if not, asks for the player's ISO and extracts it to
    // <exeDir>/game (updating `game`). Returns false if the player gives up.
    bool EnsureGameFiles(std::filesystem::path& game, const std::filesystem::path& exeDir);
    // Logs the SHA-256 of default.xex; warns (and lets the player quit) on an unknown version.
    void CheckGameVersion(const std::filesystem::path& xex);
    // Fatal error box in the player's language.
    void ShowError(const wchar_t* pt, const wchar_t* en);
    // "The game closed because of an error" box naming the files to send.
    void ReportCrash(const std::filesystem::path& logFile, const std::filesystem::path& dumpFile);
    // Development: --extract-iso <iso> <dir>.
    bool ExtractIsoForTest(const std::filesystem::path& iso, const std::filesystem::path& out);
}
