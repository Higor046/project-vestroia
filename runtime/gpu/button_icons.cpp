// Controller button icons in the game's textures (see button_icons.h).
#include "button_icons.h"
#include "../common.h"
#include "gamepad.h"
#include "vestroia.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_set>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#pragma comment(lib, "windowscodecs.lib")

namespace fs = std::filesystem;

namespace rt::gpu::icons
{
    namespace
    {
        // ---- BCn decoding ----
        void Color565(uint16_t c, uint8_t out[3])
        {
            out[0] = uint8_t(((c >> 11) & 31) * 255 / 31);
            out[1] = uint8_t(((c >> 5) & 63) * 255 / 63);
            out[2] = uint8_t((c & 31) * 255 / 31);
        }

        // BC1 colour block -> 16 RGBA texels. `fourColor` forces the 4-colour mode (BC2/BC3).
        void DecodeColor(const uint8_t* b, uint8_t out[16][4], bool fourColor)
        {
            uint16_t c0 = uint16_t(b[0] | (b[1] << 8)), c1 = uint16_t(b[2] | (b[3] << 8));
            uint8_t pal[4][4];
            Color565(c0, pal[0]);
            Color565(c1, pal[1]);
            pal[0][3] = pal[1][3] = 255;
            if (c0 > c1 || fourColor)
            {
                for (int i = 0; i < 3; i++)
                {
                    pal[2][i] = uint8_t((2 * pal[0][i] + pal[1][i]) / 3);
                    pal[3][i] = uint8_t((pal[0][i] + 2 * pal[1][i]) / 3);
                }
                pal[2][3] = pal[3][3] = 255;
            }
            else
            {
                for (int i = 0; i < 3; i++)
                {
                    pal[2][i] = uint8_t((pal[0][i] + pal[1][i]) / 2);
                    pal[3][i] = 0;
                }
                pal[2][3] = 255;
                pal[3][3] = 0;
            }
            uint32_t idx = uint32_t(b[4] | (b[5] << 8) | (b[6] << 16) | (uint32_t(b[7]) << 24));
            for (int i = 0; i < 16; i++)
                memcpy(out[i], pal[(idx >> (2 * i)) & 3], 4);
        }

        // BC3/BC4 alpha-style block -> 16 values.
        void DecodeAlpha(const uint8_t* b, uint8_t out[16])
        {
            uint8_t a[8];
            a[0] = b[0];
            a[1] = b[1];
            if (a[0] > a[1])
                for (int i = 1; i < 7; i++)
                    a[i + 1] = uint8_t(((7 - i) * a[0] + i * a[1]) / 7);
            else
            {
                for (int i = 1; i < 5; i++)
                    a[i + 1] = uint8_t(((5 - i) * a[0] + i * a[1]) / 5);
                a[6] = 0;
                a[7] = 255;
            }
            uint64_t bits = 0;
            for (int i = 0; i < 6; i++)
                bits |= uint64_t(b[2 + i]) << (8 * i);
            for (int i = 0; i < 16; i++)
                out[i] = a[(bits >> (3 * i)) & 7];
        }

        std::atomic<int> s_dumpState{ -1 }; // -1 unknown, 0 off, 1 on
        fs::path s_dumpDir;
        std::mutex s_dumpMutex;
        std::unordered_set<uint64_t> s_dumped;

        bool WritePng(const fs::path& path, uint32_t w, uint32_t h, const uint8_t* rgba)
        {
            using Microsoft::WRL::ComPtr;
            HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            ComPtr<IWICImagingFactory> factory;
            ComPtr<IWICStream> stream;
            ComPtr<IWICBitmapEncoder> encoder;
            ComPtr<IWICBitmapFrameEncode> frame;
            bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
                      SUCCEEDED(factory->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
                      SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
                      SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
                      SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
                      SUCCEEDED(frame->SetSize(w, h));
            if (ok)
            {
                // The PNG encoder takes BGRA: swap red and blue.
                std::vector<uint8_t> bgra(rgba, rgba + size_t(w) * h * 4);
                for (size_t i = 0; i < bgra.size(); i += 4)
                    std::swap(bgra[i], bgra[i + 2]);
                WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
                ok = SUCCEEDED(frame->SetPixelFormat(&format)) && format == GUID_WICPixelFormat32bppBGRA &&
                     SUCCEEDED(frame->WritePixels(h, w * 4, UINT(bgra.size()), bgra.data())) && SUCCEEDED(frame->Commit()) &&
                     SUCCEEDED(encoder->Commit());
            }
            frame.Reset();
            encoder.Reset();
            stream.Reset();
            factory.Reset();
            if (SUCCEEDED(co))
                CoUninitialize();
            return ok;
        }
    }

    bool Dumping()
    {
        int state = s_dumpState.load();
        if (state < 0)
        {
            const char* dir = getenv("BAKUGAN_TEX_DUMP");
            if (dir && *dir)
            {
                s_dumpDir = dir;
                std::error_code ec;
                fs::create_directories(s_dumpDir, ec);
                LOGI("[icons] texture dump to %s", dir);
            }
            state = (dir && *dir) ? 1 : 0;
            s_dumpState = state;
        }
        return state == 1;
    }

    bool DecodeRGBA(DXGI_FORMAT format, const uint8_t* host, uint32_t w, uint32_t h, uint32_t rowPitch, std::vector<uint8_t>& rgba)
    {
        rgba.assign(size_t(w) * h * 4, 0);
        auto put = [&](uint32_t x, uint32_t y, const uint8_t* p) {
            if (x < w && y < h)
                memcpy(&rgba[(size_t(y) * w + x) * 4], p, 4);
        };
        switch (format)
        {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
            for (uint32_t y = 0; y < h; y++)
                memcpy(&rgba[size_t(y) * w * 4], host + size_t(y) * rowPitch, size_t(w) * 4);
            return true;
        case DXGI_FORMAT_R8_UNORM:
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++)
                {
                    uint8_t v = host[size_t(y) * rowPitch + x], p[4] = { v, v, v, 255 };
                    put(x, y, p);
                }
            return true;
        case DXGI_FORMAT_R8G8_UNORM:
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++)
                {
                    const uint8_t* s = host + size_t(y) * rowPitch + x * 2;
                    uint8_t p[4] = { s[0], s[1], 0, 255 };
                    put(x, y, p);
                }
            return true;
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC5_UNORM:
        {
            uint32_t bpb = (format == DXGI_FORMAT_BC1_UNORM || format == DXGI_FORMAT_BC4_UNORM) ? 8 : 16;
            for (uint32_t by = 0; by < h / 4; by++)
                for (uint32_t bx = 0; bx < w / 4; bx++)
                {
                    const uint8_t* b = host + size_t(by) * rowPitch + size_t(bx) * bpb;
                    uint8_t texels[16][4];
                    if (format == DXGI_FORMAT_BC1_UNORM)
                        DecodeColor(b, texels, false);
                    else if (format == DXGI_FORMAT_BC2_UNORM)
                    {
                        DecodeColor(b + 8, texels, true);
                        for (int i = 0; i < 16; i++)
                            texels[i][3] = uint8_t(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
                    }
                    else if (format == DXGI_FORMAT_BC3_UNORM)
                    {
                        DecodeColor(b + 8, texels, true);
                        uint8_t a[16];
                        DecodeAlpha(b, a);
                        for (int i = 0; i < 16; i++)
                            texels[i][3] = a[i];
                    }
                    else
                    {
                        uint8_t r[16], g[16] = {};
                        DecodeAlpha(b, r);
                        if (format == DXGI_FORMAT_BC5_UNORM)
                            DecodeAlpha(b + 8, g);
                        for (int i = 0; i < 16; i++)
                        {
                            texels[i][0] = r[i];
                            texels[i][1] = g[i];
                            texels[i][2] = 0;
                            texels[i][3] = 255;
                        }
                    }
                    for (int i = 0; i < 16; i++)
                        put(bx * 4 + (i & 3), by * 4 + (i >> 2), texels[i]);
                }
            return true;
        }
        default:
            return false;
        }
    }

    void Dump(uint64_t hash, uint32_t w, uint32_t h, uint32_t guestFormat, uint32_t swizzle, const std::vector<uint8_t>& rgba)
    {
        if (!Dumping())
            return;
        {
            std::lock_guard lock(s_dumpMutex);
            if (s_dumped.size() >= 6000 || !s_dumped.insert(hash).second) // videos would make one per frame
                return;
        }
        char name[96];
        snprintf(name, sizeof(name), "%016llX_%ux%u_f%u_s%03X.png", (unsigned long long)hash, w, h, guestFormat, swizzle);
        if (!WritePng(s_dumpDir / name, w, h, rgba.data()))
            LOGW("[icons] could not write %s", name);
    }

    // ---- PlayStation glyphs over the Xbox ones ----
    namespace
    {
        enum class Glyph : uint8_t { Cross, Circle, Square, Triangle, L1, R1, L2, R2, Share, Options };
        struct Spot { uint16_t x0, y0, x1, y1; Glyph glyph; }; // inclusive pixel box of the Xbox glyph
        struct IconTexture { uint64_t hash; uint16_t w, h; std::vector<Spot> spots; };

        // From texture dumps (BAKUGAN_TEX_DUMP): the game's button atlas (256x256, k_8_8_8_8) with
        // B A Y X balls on top, BACK/START, sticks, and LB RB / LT RT pills.
        const std::vector<IconTexture>& Table()
        {
            static const std::vector<IconTexture> table = {
                { 0xEC07092E426584F3ull, 256, 256,
                  {
                      { 4, 4, 24, 24, Glyph::Circle },    // B
                      { 32, 3, 52, 23, Glyph::Cross },    // A
                      { 60, 3, 80, 23, Glyph::Triangle }, // Y
                      { 89, 3, 109, 23, Glyph::Square },  // X
                      { 2, 88, 35, 102, Glyph::L1 },      // LB
                      { 38, 88, 71, 102, Glyph::R1 },     // RB
                      { 77, 86, 90, 112, Glyph::L2 },     // LT
                      { 97, 86, 111, 112, Glyph::R2 },    // RT
                      { 130, 3, 155, 12, Glyph::Share },  // "BACK" label above the back button
                      { 170, 3, 200, 12, Glyph::Options }, // "START" label
                  } },
            };
            return table;
        }

        const IconTexture* Find(uint64_t hash)
        {
            for (const IconTexture& t : Table())
                if (t.hash == hash)
                    return &t;
            return nullptr;
        }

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

            // Straight-alpha "over" of colour (r g b, 0..255) with coverage `a` (0..1).
            void Blend(int x, int y, float r, float g, float b, float a)
            {
                if (x < 0 || y < 0 || x >= int(w) || y >= int(h) || a <= 0.0f)
                    return;
                uint8_t* p = &px[(size_t(y) * w + x) * 4];
                float dst[4];
                for (int i = 0; i < 4; i++)
                    dst[i] = map[i] >= 0 ? p[map[i]] : (i == 3 ? 255.0f : 0.0f);
                float da = dst[3] / 255.0f, oa = a + da * (1.0f - a);
                float src[3] = { r, g, b };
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

        float Clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }

        float SegmentDistance(float px, float py, float ax, float ay, float bx, float by)
        {
            float vx = bx - ax, vy = by - ay, wx = px - ax, wy = py - ay;
            float t = Clamp01((wx * vx + wy * vy) / (vx * vx + vy * vy));
            float dx = wx - t * vx, dy = wy - t * vy;
            return std::sqrt(dx * dx + dy * dy);
        }

        // Coverage of a pixel by `inside(x, y)` with 4x4 supersampling.
        template <class F>
        float Coverage(int x, int y, F&& inside)
        {
            int n = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++)
                    n += inside(x + (sx + 0.5f) / 4.0f, y + (sy + 0.5f) / 4.0f) ? 1 : 0;
            return n / 16.0f;
        }

        // Face button: dark glossy disc with the coloured PlayStation symbol.
        void PaintFace(Canvas& c, const Spot& s)
        {
            c.Clear(s.x0, s.y0, s.x1, s.y1);
            float cx = (s.x0 + s.x1 + 1) / 2.0f, cy = (s.y0 + s.y1 + 1) / 2.0f;
            float r = std::min(s.x1 - s.x0 + 1, s.y1 - s.y0 + 1) / 2.0f - 0.25f;
            float sym = r * 0.47f, t = std::max(1.4f, r * 0.19f);
            float col[3];
            switch (s.glyph)
            {
            case Glyph::Cross: col[0] = 124, col[1] = 178, col[2] = 232; break;
            case Glyph::Circle: col[0] = 255, col[1] = 102, col[2] = 102; break;
            case Glyph::Square: col[0] = 228, col[1] = 145, col[2] = 196; break;
            default: col[0] = 64, col[1] = 224, col[2] = 196; break;
            }
            for (int y = s.y0; y <= s.y1; y++)
                for (int x = s.x0; x <= s.x1; x++)
                {
                    float disc = Coverage(x, y, [&](float px, float py) { return (px - cx) * (px - cx) + (py - cy) * (py - cy) < r * r; });
                    if (disc <= 0)
                        continue;
                    // Body: vertical gradient, lighter rim, soft highlight on the upper half.
                    float k = Clamp01((y + 0.5f - (cy - r)) / (2 * r));
                    float base = 74 - 50 * k;
                    float d = std::sqrt((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy));
                    if (d > r - 1.3f)
                        base += 38;
                    c.Blend(x, y, base, base, base + 8, disc);
                    float gloss = Coverage(x, y, [&](float px, float py) {
                        float ex = (px - cx) / (r * 0.78f), ey = (py - (cy - r * 0.38f)) / (r * 0.5f);
                        return ex * ex + ey * ey < 1.0f;
                    });
                    c.Blend(x, y, 255, 255, 255, gloss * 0.16f * disc);
                    float mark = Coverage(x, y, [&](float px, float py) {
                        switch (s.glyph)
                        {
                        case Glyph::Cross:
                            return SegmentDistance(px, py, cx - sym, cy - sym, cx + sym, cy + sym) < t / 2 ||
                                   SegmentDistance(px, py, cx - sym, cy + sym, cx + sym, cy - sym) < t / 2;
                        case Glyph::Circle:
                        {
                            float dd = std::sqrt((px - cx) * (px - cx) + (py - cy) * (py - cy));
                            return std::abs(dd - sym * 1.05f) < t / 2;
                        }
                        case Glyph::Square:
                        {
                            float m = std::max(std::abs(px - cx), std::abs(py - cy));
                            return std::abs(m - sym * 0.88f) < t / 2;
                        }
                        default:
                        {
                            float ty = cy + sym * 0.12f;
                            float ax = cx, ay = ty - sym * 1.08f, bx = cx - sym * 1.1f, by = ty + sym * 0.8f, ex = cx + sym * 1.1f, ey = by;
                            return SegmentDistance(px, py, ax, ay, bx, by) < t / 2 || SegmentDistance(px, py, bx, by, ex, ey) < t / 2 ||
                                   SegmentDistance(px, py, ex, ey, ax, ay) < t / 2;
                        }
                        }
                    });
                    c.Blend(x, y, col[0], col[1], col[2], mark * disc);
                }
        }

        // Anti-aliased text coverage from GDI (Arial bold), trimmed to its ink.
        std::vector<float> TextMask(const wchar_t* text, int pixelHeight, int& tw, int& th, int charWidth = 0)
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
            HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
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
            HFONT font = CreateFontW(-pixelHeight, charWidth, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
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

        // Text coverage fitting a maxW x maxH box: drawn 4x larger, then box-filtered down (keeps letter
        // shapes at 6-10 px, squeezing horizontally if needed).
        std::vector<float> TextFit(const wchar_t* text, int maxW, int maxH, int& tw, int& th)
        {
            int bw = 0, bh = 0;
            std::vector<float> big = TextMask(text, maxH * 4 * 4 / 3, bw, bh); // cap height ~ 3/4 of the em
            tw = th = 0;
            if (big.empty())
                return big;
            th = std::min(maxH, std::max(1, int(std::lround(bh / 4.0))));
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

        // Shoulder / trigger: light rounded pill with a dark outline and L1 / R1 / L2 / R2.
        void PaintShoulder(Canvas& c, const Spot& s)
        {
            c.Clear(s.x0, s.y0, s.x1, s.y1);
            float x0 = s.x0 + 0.5f, y0 = s.y0 + 0.5f, x1 = s.x1 + 0.5f, y1 = s.y1 + 0.5f;
            float rad = std::min(x1 - x0, y1 - y0) * 0.32f;
            auto inRound = [&](float px, float py, float inset) {
                float ax = x0 + inset, ay = y0 + inset, bx = x1 - inset, by = y1 - inset, rr = std::max(rad - inset, 0.5f);
                float qx = std::max({ ax + rr - px, px - (bx - rr), 0.0f }), qy = std::max({ ay + rr - py, py - (by - rr), 0.0f });
                return px >= ax && px <= bx && py >= ay && py <= by && qx * qx + qy * qy <= rr * rr;
            };
            for (int y = s.y0; y <= s.y1; y++)
                for (int x = s.x0; x <= s.x1; x++)
                {
                    float outer = Coverage(x, y, [&](float px, float py) { return inRound(px, py, 0.0f); });
                    float inner = Coverage(x, y, [&](float px, float py) { return inRound(px, py, 1.2f); });
                    c.Blend(x, y, 28, 28, 32, outer);
                    float k = Clamp01((y + 0.5f - y0) / (y1 - y0));
                    float v = 250 - 44 * k;
                    c.Blend(x, y, v, v, v + 4, inner);
                }
            const wchar_t* label = s.glyph == Glyph::L1 ? L"L1" : s.glyph == Glyph::R1 ? L"R1" : s.glyph == Glyph::L2 ? L"L2" : L"R2";
            bool vertical = (s.y1 - s.y0) > (s.x1 - s.x0);
            int boxW = s.x1 - s.x0 + 1, boxH = s.y1 - s.y0 + 1;
            int tw = 0, th = 0;
            std::vector<float> mask = vertical ? TextFit(label, boxW - 3, 8, tw, th) : TextFit(label, boxW - 6, boxH - 6, tw, th);
            if (mask.empty())
                return;
            int ox = s.x0 + (boxW - tw) / 2;
            int oy = vertical ? s.y1 - 3 - th : s.y0 + (boxH - th) / 2; // triggers: label in the lower part
            for (int y = 0; y < th; y++)
                for (int x = 0; x < tw; x++)
                    c.Blend(ox + x, oy + y, 16, 16, 18, mask[size_t(y) * tw + x]);
        }
    }

    namespace
    {
        // Small label (white, dark outline) like the game's BACK / START captions: SHARE / OPTIONS,
        // condensed until it fits the original width.
        void PaintLabel(Canvas& c, const Spot& s)
        {
            c.Clear(s.x0, s.y0, s.x1, s.y1);
            const wchar_t* label = s.glyph == Glyph::Share ? L"SHARE" : L"OPTIONS";
            int boxW = s.x1 - s.x0 + 1, boxH = s.y1 - s.y0 + 1;
            int tw = 0, th = 0;
            std::vector<float> mask = TextFit(label, boxW - 2, boxH - 2, tw, th);
            if (mask.empty())
                return;
            int ox = s.x0 + (boxW - tw) / 2, oy = s.y0 + (boxH - th) / 2;
            auto at = [&](int x, int y) { return (x < 0 || y < 0 || x >= tw || y >= th) ? 0.0f : mask[size_t(y) * tw + x]; };
            for (int y = -1; y <= th; y++)
                for (int x = -1; x <= tw; x++)
                {
                    float outline = 0;
                    for (int dy = -1; dy <= 1; dy++)
                        for (int dx = -1; dx <= 1; dx++)
                            outline = std::max(outline, at(x + dx, y + dy));
                    c.Blend(ox + x, oy + y, 24, 24, 28, outline);
                    c.Blend(ox + x, oy + y, 255, 255, 255, at(x, y));
                }
        }
    }

    bool IsIconTexture(uint64_t hash) { return Find(hash) != nullptr; }

    bool PlayStationActive()
    {
        static std::atomic<int> setting{ -1 };
        static std::atomic<uint64_t> readAt{ 0 };
        uint64_t now = GetTickCount64();
        if (setting < 0 || now - readAt > 2000) // settings.ini may change (launcher / in-game menu)
        {
            setting = vestroia::LoadSettings().icons;
            readAt = now;
        }
        if (setting == 2)
            return true;
        if (setting == 1)
            return false;
        return vestroia::pad::LastUsedKind() == vestroia::pad::Kind::PlayStation;
    }

    uint64_t ModeSalt() { return PlayStationActive() ? 0x5053F00D5053F00Dull : 0; }

    bool Patch(uint64_t hash, uint32_t w, uint32_t h, uint32_t swizzle, std::vector<uint8_t>& rgba)
    {
        const IconTexture* t = Find(hash);
        if (!t || w != t->w || h != t->h || rgba.size() != size_t(w) * h * 4 || !PlayStationActive())
            return false;
        Canvas c{ rgba, w, h, {} };
        for (int i = 0; i < 4; i++)
        {
            uint32_t s = (swizzle >> (3 * i)) & 7;
            c.map[i] = s < 4 ? int(s) : -1;
        }
        for (const Spot& s : t->spots)
        {
            if (s.glyph <= Glyph::Triangle)
                PaintFace(c, s);
            else if (s.glyph <= Glyph::R2)
                PaintShoulder(c, s);
            else
                PaintLabel(c, s);
        }
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            LOGI("[icons] PlayStation button icons painted into texture %016llX", (unsigned long long)hash);
        }
        return true;
    }
}
