// Project Vestroia - mods (docs/MODDING.md): folders in <root>\mods\, read by the game (runtime/kernel/mod_layer.cpp) and
// listed by the launcher ("Mods" page). The player's game files are never changed: while the game runs, its reads are
// answered with the mod's files.
//   mods\<folder>\mod.ini                  name=, author=, version=, description=, link= (UTF-8, all optional)
//   mods\<folder>\files\<path>             replaces the game file with that path under game\media: an entry of the
//                                          archive (d00.arc, e.g. files\spani\title\title.dat) or a loose file (sound\...)
//   mods\<folder>\texts\<language>.txt     game texts, same format as config\lang\pt-BR.txt (pt-BR.txt, English.txt)
//   mods\<folder>\hd\<group>\<name>.png    a bigger picture, with hd\<group>\original\<name>.png = the game's picture
// Active mods and their order are in settings.ini [mods] active=<folder>|<folder>|... (the last one wins).
#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace vestroia::mods
{
    namespace fs = std::filesystem;

    struct Mod
    {
        std::wstring folder;                    // name of the folder in mods\ (what settings.ini keeps)
        fs::path dir;
        std::string name, author, version, description, link; // mod.ini; name = folder when missing
        std::vector<std::string> files;         // under files\: lowercase, '/' separated
        std::vector<std::string> texts;         // languages in texts\ ("pt-BR", "English")
        int pictures = 0;                       // pictures in hd\ that have an original
    };

    // <root>\mods (root = the folder with game\).
    fs::path Folder(const fs::path& root);
    // Every folder of mods\ (with or without mod.ini), sorted by name; folders whose name starts with '_' or '.' are not
    // mods (mods\_extracted = what tools\modkit\arc.py extracts).
    std::vector<Mod> List(const fs::path& root);
    // The active ones, in the order of `order` (settings.ini); folders that no longer exist are left out.
    std::vector<Mod> Active(const fs::path& root, const std::vector<std::wstring>& order);

    // A file replaced by more than one active mod: the last of `mods` wins.
    struct Conflict
    {
        std::string file;
        std::vector<std::string> mods; // names, in priority order
    };
    std::vector<Conflict> Conflicts(const std::vector<Mod>& active);

    // settings.ini [mods] active: folders separated by '|' (a character Windows does not allow in names).
    std::vector<std::wstring> SplitActive(const std::wstring& value);
    std::wstring JoinActive(const std::vector<std::wstring>& folders);
}
