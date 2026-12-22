// Controller button icons in the game's own textures (native renderer). The game only has Xbox
// glyphs; with the keyboard and mouse in use they become keys and a mouse, and with PlayStation icons selected (settings.ini [input] icons, or "auto" with a PlayStation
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

#include "sharp_words.h"

namespace rt::gpu::icons
{
    bool Dumping();
    // Decodes level 0 in host layout (block rows, tight `rowPitch`) to RGBA8. `w`/`h` block-aligned.
    bool DecodeRGBA(DXGI_FORMAT format, const uint8_t* host, uint32_t w, uint32_t h, uint32_t rowPitch, std::vector<uint8_t>& rgba);
    // Once per hash.
    void Dump(uint64_t hash, uint32_t w, uint32_t h, uint32_t guestFormat, uint32_t swizzle, const std::vector<uint8_t>& rgba);

    // Texture known to contain button glyphs?
    bool IsIconTexture(uint64_t hash);
    // The same atlas can reach the GPU through another fetch layout (pitch / packed mips / padding:
    // the G-Power and timing-battle minigames do this with the battle HUD atlas), which changes the
    // raw-memory hash but not the pixels. Textures of an atlas's size are therefore also matched by
    // the hash of their decoded level 0 (`pixels`, XXH3 of the RGBA8 from DecodeRGBA).
    bool IsAtlasSize(uint32_t w, uint32_t h, uint32_t guestFormat);
    // Known atlas decoded under its own hash: remembers its pixel hash (logged once, for the table).
    void NotePixels(uint64_t hash, uint64_t pixels);
    // Table hash of the atlas with these pixels, 0 if none.
    uint64_t FindByPixels(uint64_t pixels);
    // settings.ini changed (in-game menu): read the icon style again now.
    void ReloadSettings();
    // Start of a frame (renderer): which icons it shows.
    void NewFrame();
    // Part of the cache key for the icon texture `id` (table hash): changes when its icons do.
    uint64_t ModeSalt(uint64_t id);
    // Keyboard and mouse icons (key_icons.h), painted at twice the size of the texture: what goes over it. Empty with
    // another style.
    std::vector<sharp::Rect> KeyRects(uint64_t hash, uint32_t w, uint32_t h, uint32_t swizzle, const std::vector<uint8_t>& rgba);
    // Paints the PlayStation glyphs if that style is active; false (rgba untouched) otherwise.
    bool Patch(uint64_t hash, uint32_t w, uint32_t h, uint32_t swizzle, std::vector<uint8_t>& rgba);
}
