#pragma once
// Bigger pictures in the place of the game's own (option "HD textures", [graphics] hd_textures).
//
// The pack is the folder "hd" next to the game folder, made on the player's PC from their own copy of the game
// (never shipped): for each picture, <group>\<name>.png (the big one, a whole multiple of the original size) and
// <group>\original\<name>.png (the game's picture, as the game shows it). A texture of the game is matched by its
// pixels against the originals (the mean of each 4x4 block, so small differences between DXT decoders don't
// matter), once per texture content; the big picture then goes up with its own smaller copies (mipmaps).
// The active mods (kernel/mod_layer.h) can bring pictures the same way in mods\<folder>\hd\; theirs win over the pack's.
#include <cstdint>
#include <memory>
#include <vector>

namespace rt::gpu::hd
{
    struct Image
    {
        uint32_t scale = 1;                        // big picture = original x scale
        std::vector<std::vector<uint8_t>> levels;  // RGBA8, level 0 = the big picture, then halves
    };

    void SetEnabled(bool on);
    // On, and the pack (read in the background on first use) has originals of this size.
    bool Wanted(uint32_t w, uint32_t h);
    // Part of the texture cache key while on: switching the option uploads the textures again.
    uint64_t Salt();
    // The big picture for a texture of the game (decoded, RGBA8), or null.
    std::shared_ptr<const Image> Find(uint64_t contentId, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h);
}
