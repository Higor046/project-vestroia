// Project Vestroia - pictures of the Portuguese version (see translation.h). Nothing here is a game image:
// the language screen (a name in a Windows font and a flag) and the reading and writing of the textures.
#include "translation.h"
#include "translation_texture.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#pragma comment(lib, "gdi32.lib")

namespace rt::translation
{
    static uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
    static size_t AlignUp(size_t v, size_t a) { return (v + a - 1) / a * a; }

    // ----------------------------------------------------------------------------------------------------------
    // Textures (see translation_texture.h).
    // ----------------------------------------------------------------------------------------------------------
    static size_t Tiled(uint32_t x, uint32_t y, uint32_t pitch, uint32_t log2Bytes)
    {
        const uint32_t outer = (((y >> 5) * (pitch >> 5)) + (x >> 5)) << 6;
        const uint32_t oib = (outer | (y >> 1 & 7) << 3 | (x & 7)) << log2Bytes;
        const uint32_t bank = y >> 4 & 1, pipe = (x >> 3 & 3) ^ (y >> 3 & 1) << 1;
        return size_t((y & 1) << 4 | pipe << 6 | bank << 11 | (oib & 0xF) | (oib >> 4 & 1) << 5 | (oib >> 5 & 7) << 8
                      | (oib >> 8) << 12);
    }

    static uint16_t To565(Pixel p)
    {
        return uint16_t((p.r * 31 + 127) / 255 << 11 | (p.g * 63 + 127) / 255 << 5 | (p.b * 31 + 127) / 255);
    }

    static Pixel From565(uint16_t c)
    {
        const int r = c >> 11, g = c >> 5 & 63, b = c & 31;
        return { uint8_t(r << 3 | r >> 2), uint8_t(g << 2 | g >> 4), uint8_t(b << 3 | b >> 2), 255 };
    }

    static int Distance(Pixel a, Pixel b)
    {
        const int r = a.r - b.r, g = a.g - b.g, c = a.b - b.b;
        return r * r + g * g + c * c;
    }

    // One 4x4 block as DXT5. The colour ends are the two most different colours of the block: these drawings are
    // flat areas with soft edges between two of them.
    static std::array<uint8_t, 16> Dxt5(const Pixel (&px)[16])
    {
        std::array<uint8_t, 16> out{};
        uint8_t lo = 255, hi = 0;
        for (const Pixel& p : px)
        {
            lo = std::min(lo, p.a);
            hi = std::max(hi, p.a);
        }
        out[0] = hi;
        out[1] = lo;
        int alpha[8] = { hi, lo };
        for (int k = 2; k < 8; k++)
            alpha[k] = hi > lo ? ((8 - k) * hi + (k - 1) * lo) / 7 : k < 6 ? hi : k == 6 ? 0 : 255;
        uint64_t bits = 0;
        for (int i = 0; i < 16; i++)
        {
            int best = 0;
            for (int k = 1; k < 8; k++)
                if (std::abs(alpha[k] - px[i].a) < std::abs(alpha[best] - px[i].a))
                    best = k;
            bits |= uint64_t(best) << (3 * i);
        }
        for (int k = 0; k < 6; k++)
            out[2 + k] = uint8_t(bits >> (8 * k));

        // Pixels that cannot be seen do not count.
        const Pixel* first = std::find_if(px, px + 15, [](const Pixel& p) { return p.a >= 8; });
        Pixel e0 = *first, e1 = e0;
        for (int i = 0; i < 16; i++)
            for (int k = i + 1; k < 16; k++)
                if (px[i].a >= 8 && px[k].a >= 8 && Distance(px[i], px[k]) > Distance(e0, e1))
                {
                    e0 = px[i];
                    e1 = px[k];
                }
        uint16_t c0 = To565(e0), c1 = To565(e1);
        if (c0 < c1)
            std::swap(c0, c1);
        Pixel pal[4] = { From565(c0), From565(c1) };
        for (int k = 0; k < 2; k++)
        {
            const int a = 2 - k, b = 1 + k;
            pal[2 + k] = { uint8_t((a * pal[0].r + b * pal[1].r) / 3), uint8_t((a * pal[0].g + b * pal[1].g) / 3),
                           uint8_t((a * pal[0].b + b * pal[1].b) / 3), 255 };
        }
        uint32_t index = 0;
        for (int i = 0; i < 16; i++)
        {
            int best = 0;
            for (int k = 1; k < 4; k++)
                if (Distance(pal[k], px[i]) < Distance(pal[best], px[i]))
                    best = k;
            index |= uint32_t(best) << (2 * i);
        }
        memcpy(&out[8], &c0, 2);
        memcpy(&out[10], &c1, 2);
        memcpy(&out[12], &index, 4);
        return out;
    }

    static size_t BlockAt(const std::vector<uint8_t>& file, size_t xtx, uint32_t bx, uint32_t by)
    {
        const uint32_t pitch = uint32_t(AlignUp((Be32(&file[xtx + 44]) >> 22 & 0x1FF) * 32 / 4, 32));
        return xtx + 68 + Tiled(bx, by, pitch, 4);
    }

    // Writes whole 4x4 blocks into a tiled DXT5 texture ("XTX" at `xtx`): x, y, w and h are multiples of 4.
    bool WriteBlocks(std::vector<uint8_t>& file, size_t xtx, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                     const std::vector<Pixel>& px)
    {
        for (uint32_t by = 0; by < h / 4; by++)
            for (uint32_t bx = 0; bx < w / 4; bx++)
            {
                Pixel block[16];
                for (uint32_t i = 0; i < 16; i++)
                    block[i] = px[(by * 4 + i / 4) * w + bx * 4 + i % 4];
                const auto data = Dxt5(block);
                const size_t at = BlockAt(file, xtx, x / 4 + bx, y / 4 + by);
                if (at + 16 > file.size())
                    return false;
                for (size_t k = 0; k < 16; k++)
                    file[at + (k ^ 1)] = data[k]; // 8-in-16
            }
        return true;
    }

    std::vector<uint8_t> PlainBlocks(const std::vector<uint8_t>& file, size_t xtx, uint32_t w, uint32_t h, size_t& size)
    {
        const size_t pitch = AlignUp((Be32(&file[xtx + 44]) >> 22 & 0x1FF) * 32 / 4, 32);
        size = pitch * AlignUp(h / 4, 32) * 16;
        std::vector<uint8_t> out(size_t(w / 4) * (h / 4) * 16);
        if (xtx + 68 + size > file.size())
            return {};
        for (uint32_t i = 0; i < out.size() / 16; i++)
        {
            const size_t at = BlockAt(file, xtx, i % (w / 4), i / (w / 4));
            if (at + 16 > file.size())
                return {};
            for (size_t k = 0; k < 16; k++)
                out[i * 16 + k] = file[at + (k ^ 1)];
        }
        return out;
    }

    // Finds texture `index` of `count`: tiled DXT5 of the given size. 0 if the file is not as expected.
    size_t FindTexture(const std::vector<uint8_t>& file, uint32_t index, uint32_t count, uint32_t width, uint32_t height)
    {
        constexpr size_t kPar = 0x20;
        if (file.size() < 0x120 || memcmp(&file[kPar], "PAR\2", 4) != 0 || Be32(&file[kPar + 8]) != count)
            return 0;
        const size_t at = kPar + Be32(&file[kPar + 0x10 + index * 4]);
        if (at + 68 > file.size() || memcmp(&file[at], "XTX\0", 4) != 0)
            return 0;
        const uint32_t f0 = Be32(&file[at + 44]), f1 = Be32(&file[at + 48]), f2 = Be32(&file[at + 52]);
        const bool dxt5 = (f1 & 63) == 20 && (f1 >> 6 & 3) == 1 && f0 >> 31;
        return dxt5 && (f2 & 0x1FFF) + 1 == width && (f2 >> 13 & 0x1FFF) + 1 == height ? at : 0;
    }

    // The smaller copies (mip levels) still have the old words: use only the full size.
    void DropSmallerCopies(std::vector<uint8_t>& file, size_t xtx)
    {
        uint32_t f4 = Be32(&file[xtx + 60]) & ~(0xFu << 6); // mip_max_level
        for (int k = 0; k < 4; k++)
            file[xtx + 60 + k] = uint8_t(f4 >> (24 - 8 * k));
    }

    // The flag of Brazil (20 x 14 modules, official proportions) filling w x h.
    static Pixel Flag(double x, double y, double w, double h)
    {
        const double X = x / w * 20 - 10, Y = y / h * 14 - 7;
        constexpr Pixel green{ 0, 151, 57, 255 }, yellow{ 254, 221, 0, 255 }, blue{ 1, 33, 105, 255 }, white{ 255, 255, 255, 255 };
        if (std::abs(X) / 8.3 + std::abs(Y) / 5.3 > 1)
            return green;
        if (X * X + Y * Y > 3.5 * 3.5)
            return yellow;
        const double r = std::hypot(X + 2, Y - 7);
        return r > 8.0 && r < 8.5 ? white : blue;
    }

    // Coverage (0-255) of `word` in w x h pixels, centred, its capitals going from capTop to baseline.
    static std::vector<uint8_t> DrawWord(const wchar_t* word, int w, int h, int capTop, int baseline, int width)
    {
        constexpr int S = 4; // drawn 4x larger, then reduced
        std::vector<uint8_t> out(size_t(w) * h);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w * S;
        bi.bmiHeader.biHeight = -h * S;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!dc || !bmp)
        {
            if (bmp)
                DeleteObject(bmp);
            if (dc)
                DeleteDC(dc);
            return out;
        }
        auto font = [](int em, int average) {
            return CreateFontW(-em, average, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                               CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Verdana");
        };
        // Verdana: capitals are 0.727 of the size. The word is then stretched to `width`.
        const int em = int(std::lround((baseline - capTop) * S / 0.727)), len = int(wcslen(word));
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        HFONT natural = font(em, 0);
        HGDIOBJ oldFont = SelectObject(dc, natural);
        TEXTMETRICW tm{};
        SIZE size{ 1, 1 };
        GetTextMetricsW(dc, &tm);
        GetTextExtentPoint32W(dc, word, len, &size);
        HFONT wide = font(em, std::max(1, int(std::lround(double(tm.tmAveCharWidth) * width * S / std::max<LONG>(1, size.cx)))));
        SelectObject(dc, wide);
        SetTextColor(dc, RGB(255, 255, 255));
        SetBkMode(dc, TRANSPARENT);
        SetTextAlign(dc, TA_CENTER | TA_BASELINE);
        TextOutW(dc, w * S / 2, baseline * S, word, len);
        GdiFlush();
        const uint8_t* p = static_cast<const uint8_t*>(bits);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                int sum = 0;
                for (int k = 0; k < S * S; k++)
                    sum += p[((y * S + k / S) * w * S + x * S + k % S) * 4 + 1];
                out[size_t(y) * w + x] = uint8_t(sum / (S * S));
            }
        SelectObject(dc, oldFont);
        SelectObject(dc, oldBmp);
        DeleteObject(natural);
        DeleteObject(wide);
        DeleteObject(bmp);
        DeleteDC(dc);
        return out;
    }

    bool PatchLanguageScreen(std::vector<uint8_t>& file)
    {
        // Lan_16, Lan_16_2 (the names) and Lan_256 (the flags).
        const size_t names = FindTexture(file, 1, 3, 512, 512), flags = FindTexture(file, 2, 3, 256, 256);
        if (!names || !flags)
            return false;
        DropSmallerCopies(file, names);
        DropSmallerCopies(file, flags);

        // Name: the row of "Svenska" (y 252-291), centred on x = 143 like the others.
        {
            constexpr int X = 16, W = 256, Y = 252, H = 40;
            const auto alpha = DrawWord(L"Português", W, H, 261 - Y, 283 - Y, 176);
            std::vector<Pixel> px(size_t(W) * H, Pixel{ 255, 255, 255, 0 });
            for (size_t i = 0; i < px.size(); i++)
                px[i].a = alpha[i];
            if (!WriteBlocks(file, names, X, Y, W, H, px))
                return false;
        }
        // Flag: x 2-68, y 157-201 with a 3-pixel black frame.
        constexpr int X = 0, W = 72, Y = 156, H = 48, S = 4;
        std::vector<Pixel> px(size_t(W) * H);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
            {
                const int gx = X + x, gy = Y + y;
                Pixel& p = px[size_t(y) * W + x];
                if (gx < 2 || gx > 68 || gy < 157 || gy > 201)
                    continue;
                p.a = 255;
                if (gx < 5 || gx > 65 || gy < 160 || gy > 198)
                    continue;
                int r = 0, g = 0, b = 0;
                for (int k = 0; k < S * S; k++)
                {
                    const Pixel c = Flag(gx - 5 + (k % S + 0.5) / S, gy - 160 + (k / S + 0.5) / S, 61, 39);
                    r += c.r;
                    g += c.g;
                    b += c.b;
                }
                p.r = uint8_t(r / (S * S));
                p.g = uint8_t(g / (S * S));
                p.b = uint8_t(b / (S * S));
            }
        return WriteBlocks(file, flags, X, Y, W, H, px);
    }

    Pixel ReadPixel(const std::vector<uint8_t>& file, size_t xtx, uint32_t x, uint32_t y)
    {
        const size_t at = BlockAt(file, xtx, x / 4, y / 4);
        if (at + 16 > file.size())
            return {};
        uint8_t b[16];
        for (size_t k = 0; k < 16; k++)
            b[k] = file[at + (k ^ 1)];
        const int i = int(y % 4 * 4 + x % 4);
        uint64_t bits = 0;
        for (int k = 0; k < 6; k++)
            bits |= uint64_t(b[2 + k]) << (8 * k);
        const int code = int(bits >> (3 * i) & 7), a0 = b[0], a1 = b[1];
        const int alpha = code == 0 ? a0 : code == 1 ? a1 : a0 > a1 ? ((8 - code) * a0 + (code - 1) * a1) / 7
                        : code == 6 ? 0 : code == 7 ? 255 : ((6 - code) * a0 + (code - 1) * a1) / 5;
        const Pixel c0 = From565(uint16_t(b[8] | b[9] << 8)), c1 = From565(uint16_t(b[10] | b[11] << 8));
        const int c = b[12 + i / 4] >> (i % 4 * 2) & 3, w = c == 0 ? 3 : c == 1 ? 0 : c == 2 ? 2 : 1;
        return { uint8_t((w * c0.r + (3 - w) * c1.r) / 3), uint8_t((w * c0.g + (3 - w) * c1.g) / 3),
                 uint8_t((w * c0.b + (3 - w) * c1.b) / 3), uint8_t(alpha) };
    }
}
