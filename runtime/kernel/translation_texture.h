// Textures inside an unpacked menu file: "PAR" at 0x20 with the "XTX" textures, then the layout of the screen.
// "XTX": 68 bytes (the GPU's texture description, six words, at +44), then the tiled pixels. Only DXT5 is handled.
#pragma once
#include <cstdint>
#include <vector>

namespace rt::translation
{
    struct Pixel { uint8_t r = 0, g = 0, b = 0, a = 0; };

    // Finds texture `index` of `count`: tiled DXT5 of the given size. 0 if the file is not as expected.
    size_t FindTexture(const std::vector<uint8_t>& file, uint32_t index, uint32_t count, uint32_t width, uint32_t height);
    Pixel ReadPixel(const std::vector<uint8_t>& file, size_t xtx, uint32_t x, uint32_t y);
    // Writes whole 4x4 blocks: x, y, w and h are multiples of 4.
    bool WriteBlocks(std::vector<uint8_t>& file, size_t xtx, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                     const std::vector<Pixel>& px);
    // The 4x4 blocks of the whole image in reading order. `size`: bytes that the tiled image takes in the file.
    std::vector<uint8_t> PlainBlocks(const std::vector<uint8_t>& file, size_t xtx, uint32_t w, uint32_t h, size_t& size);
    // The smaller copies (mip levels) still have the old words: use only the full size.
    void DropSmallerCopies(std::vector<uint8_t>& file, size_t xtx);
}
