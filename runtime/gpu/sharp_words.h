// Menu images whose words were written again by the translation (runtime/kernel/translation_words.cpp): the game keeps
// its own size, and the renderer shows them at twice the resolution - the words drawn at that size, the rest of the
// image enlarged - so that the letters have smooth edges on big screens.
#pragma once
#include <cstdint>
#include <vector>

namespace rt::gpu::sharp
{
    constexpr uint32_t kScale = 2;

    struct Rect
    {
        uint32_t x = 0, y = 0, w = 0, h = 0; // in pixels of the game's image
        std::vector<uint8_t> rgba;           // (w * kScale) x (h * kScale)
    };
    struct Image
    {
        uint64_t icons = 0; // content id of the image before the translation, if it has controller buttons (button_icons.h)
        std::vector<Rect> words;
    };

    // `blocks`: the image as the GPU will read it (level 0, tiled). `before`: the original one, block rows in order (DXT5).
    void Register(const uint8_t* blocks, size_t size, const std::vector<uint8_t>& before, uint32_t w, uint32_t h, std::vector<Rect> words);
    // By content hash (renderer.cpp GetTexture). Stays valid.
    const Image* Find(uint64_t content);
    // All the levels (each half the size of the one before) of the image at kScale times w x h.
    std::vector<std::vector<uint8_t>> Build(const Image& image, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h);
}
