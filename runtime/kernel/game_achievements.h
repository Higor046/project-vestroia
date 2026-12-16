// Project Vestroia - achievements in the game: the title decides when a goal is met and calls XUserWriteAchievements;
// this records it, and the presenter shows the notice (gpu/achievement_toast.h).
#pragma once
#include "achievements.h" // common

#include <cstdint>
#include <filesystem>

namespace rt::achievements
{
    // After default.xex is loaded: reads the official list from it and copies it to userdata\achievements for the
    // launcher, loads the progress and prepares the icons (background thread).
    void Init(const std::filesystem::path& userRoot);

    // XMsgStartIORequest(0xFB, 0x000B0008): `buffer` = { count, list of { user, achievement id } } (guest).
    void OnWriteAchievements(uint32_t buffer, uint32_t length);

    // Constant after Init.
    const vestroia::achievements::Catalog& GetCatalog();
    vestroia::achievements::Unlocked GetUnlocked(); // copy, any thread
    // The icon atlas, null until the background thread has it.
    const vestroia::achievements::Atlas* GetAtlas();
}
