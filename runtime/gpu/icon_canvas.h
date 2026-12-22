// Drawing inside the pixels of a game texture: shapes with 4x4 supersampling, and text (GDI). Used for the button
// icons (button_icons.cpp, key_icons.cpp).
#pragma once
#include "../common.h" // before windows.h

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace rt::gpu::icons
{
    struct Box { uint16_t x0, y0, x1, y1; }; // pixels, both ends included

    struct Rgb { float r, g, b; };
    constexpr Rgb kDark{ 28, 32, 44 };     // disc / outline
    constexpr Rgb kLight{ 182, 200, 222 }; // L / R shapes
    constexpr Rgb kDim{ 104, 118, 140 };   // D-pad arms not highlighted
    constexpr Rgb kBright{ 226, 236, 250 };

    // RGBA in the texture's own component order; the fetch swizzle says which component each
    // shader channel (R G B A) reads, so painting goes through that mapping.
    struct Canvas
    {
        std::vector<uint8_t>& px;
        uint32_t w, h;
        int map[4]; // shader channel -> stored component (-1: constant)

        void Clear(int x0, int y0, int x1, int y1)
        {
            for (int y = std::max(y0, 0); y <= std::min(y1, int(h) - 1); y++)
                for (int x = std::max(x0, 0); x <= std::min(x1, int(w) - 1); x++)
                    memset(&px[(size_t(y) * w + x) * 4], 0, 4);
        }

        // Straight-alpha "over" with coverage `a` (0..1).
        void Blend(int x, int y, Rgb c, float a)
        {
            if (x < 0 || y < 0 || x >= int(w) || y >= int(h) || a <= 0.0f)
                return;
            uint8_t* p = &px[(size_t(y) * w + x) * 4];
            float dst[4];
            for (int i = 0; i < 4; i++)
                dst[i] = map[i] >= 0 ? p[map[i]] : (i == 3 ? 255.0f : 0.0f);
            float da = dst[3] / 255.0f, oa = a + da * (1.0f - a);
            float src[3] = { c.r, c.g, c.b };
            for (int i = 0; i < 3; i++)
            {
                float v = oa > 0 ? (src[i] * a + dst[i] * da * (1.0f - a)) / oa : 0.0f;
                if (map[i] >= 0)
                    p[map[i]] = uint8_t(std::clamp(v, 0.0f, 255.0f) + 0.5f);
            }
            if (map[3] >= 0)
                p[map[3]] = uint8_t(std::clamp(oa * 255.0f, 0.0f, 255.0f) + 0.5f);
        }
    };

    inline float Clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }

    inline float SegmentDistance(float px, float py, float ax, float ay, float bx, float by)
    {
        float vx = bx - ax, vy = by - ay, wx = px - ax, wy = py - ay;
        float t = Clamp01((wx * vx + wy * vy) / (vx * vx + vy * vy));
        float dx = wx - t * vx, dy = wy - t * vy;
        return std::sqrt(dx * dx + dy * dy);
    }

    // Paints `inside(x, y)` (sub-pixel coordinates) inside the spot with 4x4 supersampling.
    template <class F>
    void Fill(Canvas& c, const Box& s, Rgb color, F&& inside, float alpha = 1.0f)
    {
        for (int y = s.y0; y <= s.y1; y++)
            for (int x = s.x0; x <= s.x1; x++)
            {
                int n = 0;
                for (int sy = 0; sy < 4; sy++)
                    for (int sx = 0; sx < 4; sx++)
                        n += inside(x + (sx + 0.5f) / 4.0f, y + (sy + 0.5f) / 4.0f) ? 1 : 0;
                if (n)
                    c.Blend(x, y, color, alpha * n / 16.0f);
            }
    }

    // Rounded rectangle (corner radii top / bottom), optionally grown by `grow`.
    inline bool InRoundRect(float px, float py, float x0, float y0, float x1, float y1, float rTop, float rBottom, float grow = 0)
    {
        x0 -= grow, y0 -= grow, x1 += grow, y1 += grow;
        rTop = std::max(rTop + grow, 0.0f);
        rBottom = std::max(rBottom + grow, 0.0f);
        if (px < x0 || px > x1 || py < y0 || py > y1)
            return false;
        float r = py < (y0 + y1) / 2 ? rTop : rBottom;
        float cy = py < (y0 + y1) / 2 ? y0 + r : y1 - r;
        float qx = std::max({ x0 + r - px, px - (x1 - r), 0.0f });
        float qy = py < (y0 + y1) / 2 ? std::max(cy - py, 0.0f) : std::max(py - cy, 0.0f);
        return qx * qx + qy * qy <= r * r;
    }

    // ---- text: GDI (Arial bold) drawn 4x larger, box-filtered down to fit ----
    inline std::vector<float> TextMask(const wchar_t* text, int pixelHeight, int& tw, int& th)
    {
        tw = th = 0;
        const int W = 512, H = 160;
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        std::vector<float> out;
        if (!dc || !bmp || !bits)
        {
            if (bmp)
                DeleteObject(bmp);
            if (dc)
                DeleteDC(dc);
            return out;
        }
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        HFONT font = CreateFontW(-pixelHeight, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Arial");
        HGDIOBJ oldFont = SelectObject(dc, font);
        memset(bits, 0, size_t(W) * H * 4);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        TextOutW(dc, 4, 4, text, int(wcslen(text)));
        GdiFlush();
        const uint8_t* p = static_cast<const uint8_t*>(bits);
        int x0 = W, y0 = H, x1 = -1, y1 = -1;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                if (p[(y * W + x) * 4 + 1] > 8)
                    x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
        if (x1 >= 0)
        {
            tw = x1 - x0 + 1;
            th = y1 - y0 + 1;
            out.resize(size_t(tw) * th);
            for (int y = 0; y < th; y++)
                for (int x = 0; x < tw; x++)
                    out[size_t(y) * tw + x] = p[((y + y0) * W + x + x0) * 4 + 1] / 255.0f;
        }
        SelectObject(dc, oldFont);
        SelectObject(dc, oldBmp);
        DeleteObject(font);
        DeleteObject(bmp);
        DeleteDC(dc);
        return out;
    }

    inline std::vector<float> TextFit(const wchar_t* text, int maxW, int maxH, int& tw, int& th)
    {
        int bw = 0, bh = 0;
        // Drawn `ss` times larger, then filtered down; large text uses less oversampling so the
        // glyphs still fit the GDI bitmap (160 px tall) and are not cut off.
        int ss = 4;
        while (ss > 1 && maxH * ss * 4 / 3 > 140)
            ss--;
        std::vector<float> big = TextMask(text, maxH * ss * 4 / 3, bw, bh); // cap height ~ 3/4 of the em
        tw = th = 0;
        if (big.empty() || maxW < 1 || maxH < 1)
            return {};
        th = std::min(maxH, std::max(1, int(std::lround(bh / float(ss)))));
        float sy = float(bh) / th;
        tw = std::min(maxW, std::max(1, int(std::lround(bw / sy))));
        float sx = float(bw) / tw;
        std::vector<float> out(size_t(tw) * th);
        for (int y = 0; y < th; y++)
            for (int x = 0; x < tw; x++)
            {
                float x0 = x * sx, x1 = (x + 1) * sx, y0 = y * sy, y1 = (y + 1) * sy, sum = 0, area = 0;
                for (int by = int(y0); by < int(std::ceil(y1)) && by < bh; by++)
                    for (int bx = int(x0); bx < int(std::ceil(x1)) && bx < bw; bx++)
                    {
                        float wx = std::min(x1, bx + 1.0f) - std::max(x0, float(bx));
                        float wy = std::min(y1, by + 1.0f) - std::max(y0, float(by));
                        sum += big[size_t(by) * bw + bx] * wx * wy;
                        area += wx * wy;
                    }
                out[size_t(y) * tw + x] = area > 0 ? std::min(1.0f, sum / area * 1.15f) : 0.0f;
            }
        return out;
    }

    // Text centered on (cx, cy) inside maxW x maxH; `outline` adds a 1 px dark halo.
    inline void Text(Canvas& c, const wchar_t* text, float cx, float cy, int maxW, int maxH, Rgb color, bool outline = false)
    {
        int tw = 0, th = 0;
        std::vector<float> mask = TextFit(text, maxW, maxH, tw, th);
        if (mask.empty())
            return;
        int ox = int(std::lround(cx - tw / 2.0f)), oy = int(std::lround(cy - th / 2.0f));
        auto at = [&](int x, int y) { return (x < 0 || y < 0 || x >= tw || y >= th) ? 0.0f : mask[size_t(y) * tw + x]; };
        for (int y = -1; y <= th; y++)
            for (int x = -1; x <= tw; x++)
            {
                if (outline)
                {
                    float o = 0;
                    for (int dy = -1; dy <= 1; dy++)
                        for (int dx = -1; dx <= 1; dx++)
                            o = std::max(o, at(x + dx, y + dy));
                    c.Blend(ox + x, oy + y, kDark, o);
                }
                c.Blend(ox + x, oy + y, color, at(x, y));
            }
    }
}
