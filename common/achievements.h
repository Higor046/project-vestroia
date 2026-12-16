// Project Vestroia - the game's achievements, shared by the game and the launcher.
// The official list (names, texts, points, icons) is a resource of the player's own default.xex (an "XDBF" file:
// 5 languages, no Portuguese). The game writes a copy of that resource to userdata\achievements\game.xdbf at
// start, so the launcher can show the list too; nothing of it is in the repository. The Portuguese texts are ours
// (achievements_pt.inc). Progress: userdata\achievements\unlocked.tsv, one "<id>\t<unix time>" per line.
#pragma once
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace vestroia::achievements
{
    namespace fs = std::filesystem;

    enum Language { kPortuguese, kEnglish, kGerman, kFrench, kSpanish, kItalian, kLanguages };

    struct Text
    {
        std::string name;
        std::string howTo;    // while locked
        std::string unlocked; // once unlocked
    };
    struct Item
    {
        uint32_t id = 0;
        int points = 0; // gamerscore
        Text text[kLanguages];
        std::vector<uint8_t> png; // 64x64 icon
    };
    struct Catalog
    {
        std::vector<Item> items;
        int points = 0; // sum
        const Item* Find(uint32_t id) const;
    };

    // Every offset and size is checked: a damaged file gives false, never a crash.
    bool Parse(const uint8_t* data, size_t size, Catalog& out);

    // `userdata` = the userdata folder of the install.
    bool LoadCatalog(const fs::path& userdata, Catalog& out);
    bool SaveCatalog(const fs::path& userdata, const uint8_t* data, size_t size); // only if different

    using Unlocked = std::map<uint32_t, int64_t>; // id -> unix time
    Unlocked LoadUnlocked(const fs::path& userdata);
    bool SaveUnlocked(const fs::path& userdata, const Unlocked& unlocked); // temporary file, then renamed
    fs::path UnlockedPath(const fs::path& userdata);

    // settings.ini [game] achievement_language: 0 automatic (the language of Project Vestroia), 1 Portuguese,
    // 2 English, 3 German, 4 French, 5 Spanish, 6 Italian.
    Language ResolveLanguage(int setting);
    const char* LanguageName(int setting); // for the option list; 0 is translated
    // Falls back to English when a text is missing.
    const Text& TextOf(const Item& item, Language language);
    const char* UnlockedTitle(Language language); // "Achievement unlocked"

    // Icons and the toast's sphere in one RGBA picture. Cells of 64x64, 8 per row: the items in catalog order in
    // color, then the same in grey (locked); below them the sphere, kSphere x kSphere.
    constexpr int kIcon = 64, kColumns = 8, kSphere = 176;
    struct Atlas
    {
        int width = 0, height = 0, rows = 0, sphereY = 0;
        std::vector<uint8_t> rgba;
    };
    Atlas BuildAtlas(const Catalog& catalog);
}
