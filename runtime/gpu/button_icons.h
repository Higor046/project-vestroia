// Controller button icons in the game's own textures (native renderer). The game only has Xbox
// glyphs; with PlayStation icons selected (settings.ini [input] icons, or "auto" with a PlayStation
// pad in use) the textures that hold them are decoded on upload and our own cross / circle / square /
// triangle are painted over the A / B / X / Y glyphs. Nothing from the game is stored: the table only
// holds content hashes and rectangles.
//
// Diagnostics: BAKUGAN_TEX_DUMP=<dir> writes every distinct texture (level 0) the game uses as
// <hash>_<w>x<h>_f<format>_s<swizzle>.png (raw channels, before the fetch swizzle).
#pragma once
#include <cstdint>
#include <vector>

#include <dxgiformat.h>

namespace rt::gpu::icons
{
    bool Dumping();
    // Decodes level 0 in host layout (block rows, tight `rowPitch`) to RGBA8. `w`/`h` block-aligned.
    bool DecodeRGBA(DXGI_FORMAT format, const uint8_t* host, uint32_t w, uint32_t h, uint32_t rowPitch, std::vector<uint8_t>& rgba);
    // Once per hash.
    void Dump(uint64_t hash, uint32_t w, uint32_t h, uint32_t guestFormat, uint32_t swizzle, const std::vector<uint8_t>& rgba);

    // Texture known to contain button glyphs?
    bool IsIconTexture(uint64_t hash);
    // settings.ini changed (in-game menu): read the icon style again now.
    void ReloadSettings();
    // Part of the cache key for icon textures: changes when the icon style changes.
    uint64_t ModeSalt();
    // Paints the PlayStation glyphs if that style is active; false (rgba untouched) otherwise.
    bool Patch(uint64_t hash, uint32_t w, uint32_t h, uint32_t swizzle, std::vector<uint8_t>& rgba);
}
