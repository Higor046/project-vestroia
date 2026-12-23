// Project Vestroia - the active mods in the game (common/mods.h, docs/MODDING.md): the second stage of the layer over
// the game's archive (archive_overlay.h), their loose files, and the list the HD pictures read (gpu/hd_textures.cpp).
#pragma once
#include <filesystem>
#include <vector>

namespace vestroia::mods { struct Mod; }
namespace rt::archive { class Builder; }

namespace rt::modlayer
{
    // settings.ini [mods] active, read once (and written to bakugan.log), in priority order: the last one wins.
    const std::vector<vestroia::mods::Mod>& Active();
    // files\ entries of the archive and texts\.
    void Apply(archive::Builder& builder);
    // A loose game file (under game\media) that an active mod replaces: the mod's file; other paths come back unchanged.
    std::filesystem::path Redirect(const std::filesystem::path& hostPath);
}
