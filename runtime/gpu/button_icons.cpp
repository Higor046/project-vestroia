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
#include <unordered_map>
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
        // BAKUGAN_TEX_DUMP_AFTER=<seconds>: only textures first used after that (writing PNGs slows the
        // game, which throws scripted routes off; mid-battle minigame atlases load late anyway).
        static uint64_t start = GetTickCount64();
        static const uint64_t afterMs = [] {
            const char* v = getenv("BAKUGAN_TEX_DUMP_AFTER");
            return v ? uint64_t(atof(v) * 1000.0) : 0;
        }();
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
        return state == 1 && GetTickCount64() - start >= afterMs;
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
        if (!Dumping() || guestFormat == 2) // format 2: video frames, a new texture every frame
            return;
        // BAKUGAN_TEX_DUMP_ONLY=1024x512,256x256: only these sizes (keeps the game at full speed).
        static const std::string only = [] { const char* v = getenv("BAKUGAN_TEX_DUMP_ONLY"); return std::string(v ? v : ""); }();
        if (!only.empty())
        {
            char size[32];
            snprintf(size, sizeof(size), "%ux%u", w, h);
            if (("," + only + ",").find("," + std::string(size) + ",") == std::string::npos)
                return;
        }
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
    // Style (reference supplied by the user): face buttons = dark disc with a coloured ring and
    // symbol; L / R / L1 / L2... = light blue-grey shapes with dark lettering; OPTIONS / SHARE = small
    // caption over a pill; D-pad = four arms, the highlighted ones bright.
    namespace
    {
        enum class Glyph : uint8_t
        {
            Cross, Circle, Square, Triangle,     // face
            L1, R1, L2, R2,                      // shoulders / triggers
            Share, Options,                      // BACK / START (caption + button)
            StickL, StickR, StickL3, StickR3,    // analog sticks (move / press)
            DpadUD, DpadLR, DpadR, DpadL, Dpad,  // D-pad with highlighted arms
            Pad,                                 // picture of the whole controller
            PadGlow,                             // same, with a red glow around it (selected)
            Erase,                               // just clear the box (leftovers of a replaced glyph)
            LabelL,                              // bare "LS" caption -> "L" (white, dark outline)
        };
        // Inclusive pixel box of the Xbox glyph. `round`: the glyph sits on other artwork, so only
        // the disc inscribed in the box is replaced (face buttons).
        struct Spot { uint16_t x0, y0, x1, y1; Glyph glyph; bool round = false; };
        // `format`: guest texture format (k_DXT4_5 = 20, k_8_8_8_8 = 6).
        struct IconTexture { uint64_t hash; uint16_t w, h; uint8_t format; std::vector<Spot> spots; uint64_t pixels = 0; };

        // From texture dumps (BAKUGAN_TEX_DUMP, see docs\PIPELINE.md): the button atlas (256x256,
        // k_8_8_8_8) and the UI atlases (DXT5) that carry Xbox buttons of their own.
        const std::vector<IconTexture>& Table()
        {
            static const std::vector<IconTexture> table = {
                { 0x83B5837F60704A2Cull, 1024, 512, 20, // battle HUD / tutorial
                  {
                      { 365, 4, 585, 174, Glyph::Pad },      // Xbox 360 controller
                      { 371, 193, 442, 223, Glyph::L1 },     // LB
                      { 454, 192, 526, 222, Glyph::R1 },     // RB
                      { 768, 284, 796, 331, Glyph::L2 },     // LT
                      { 806, 284, 836, 331, Glyph::R2 },     // RT (throw)
                      { 439, 288, 480, 329, Glyph::Options }, // START (Info)
                      { 374, 301, 419, 329, Glyph::StickL }, // "LS"
                      { 242, 356, 299, 412, Glyph::Cross },  // A
                  }, 0x3907C92E5DAFF1D1ull },
                { 0x27FAA840DA560B8Aull, 1024, 1024, 20, // menus
                  {
                      { 673, 26, 744, 56, Glyph::L1 },       // LB
                      { 756, 26, 827, 56, Glyph::R1 },       // RB
                      { 438, 329, 470, 360, Glyph::Cross },  // A
                  }, 0x008AF60A3E463C99ull },
                { 0x9C9B03C6D8BF70C6ull, 1024, 1024, 20, // battle HUD
                  {
                      { 351, 503, 381, 534, Glyph::Square, true }, // X on the card icon
                  }, 0x82B4A5B3D48667CFull },
                { 0xD849ABF336BB656Eull, 1024, 256, 20, // dialogue box ("next" prompt)
                  {
                      { 746, 2, 778, 33, Glyph::Cross },    // A
                      { 748, 63, 781, 96, Glyph::Cross },   // A (outline)
                  } },
                { 0xD81AC1F05EC679ACull, 1024, 512, 20, // "PRESS A" and friends
                  {
                      { 610, 299, 640, 328, Glyph::Cross, true },  // PRESS (A), blue
                      { 610, 335, 640, 364, Glyph::Cross, true },  // PRESS (A), red
                      { 252, 413, 283, 444, Glyph::Circle, true }, // B on the "back" icon
                      { 488, 385, 544, 429, Glyph::Pad },          // small Xbox 360 controller
                  }, 0xEE00FCA189DC6177ull },
                { 0xAEBEC5E0D5A88B50ull, 1024, 512, 20, // battle minigames (Power / Shooting / Timing)
                  {
                      { 12, 4, 242, 182, Glyph::PadGlow },    // Xbox 360 controller, red glow
                      { 16, 192, 236, 362, Glyph::Pad },      // Xbox 360 controller
                      { 266, 244, 298, 274, Glyph::Options }, // START ("Info")
                      { 264, 292, 318, 346, Glyph::Cross },   // A
                      { 331, 293, 384, 346, Glyph::Square },  // X
                      { 398, 289, 455, 333, Glyph::Pad },     // small controller
                      { 488, 252, 525, 313, Glyph::R2 },      // "R" trigger
                      { 6, 377, 69, 436, Glyph::StickL },     // "LS"
                      { 378, 368, 452, 414, Glyph::StickL },  // "LS" over the arrow
                      { 394, 415, 452, 420, Glyph::Erase },   // rest of that stick, above the arrow
                      { 386, 415, 393, 417, Glyph::Erase },   // ... and beside the arrow tip
                  } },
                { 0xDFC8F856AB5567B7ull, 1024, 1024, 20, // battle minigame instructions
                  {
                      { 464, 123, 531, 185, Glyph::StickL },  // "quickly moving LS
                      { 645, 123, 712, 185, Glyph::StickR },  //  and RS"
                      { 314, 299, 345, 353, Glyph::R2 },      // "using RT"
                      { 483, 425, 541, 478, Glyph::StickL },  // "moving the LS"
                      { 369, 496, 427, 549, Glyph::StickL },  // "Move LS"
                      { 33, 622, 144, 673, Glyph::L1 },       // LB
                      { 166, 622, 277, 674, Glyph::R1 },      // RB
                      { 550, 699, 608, 757, Glyph::Cross },   // PRESS A
                  } },
                { 0x310943451D27014Cull, 512, 512, 20, // Shooting Battle ("LS AIM", "RT PULL")
                  {
                      { 8, 176, 68, 216, Glyph::LabelL },     // "LS" caption over the stick
                      { 206, 116, 276, 242, Glyph::R2 },      // RT
                  } },
                { 0x51D49491807EC2DCull, 1024, 1024, 20, // store / collection screens
                  {
                      { 582, 260, 655, 292, Glyph::R1 },      // RB
                      { 752, 261, 823, 291, Glyph::L1 },      // LB
                  } },
                { 0xEC07092E426584F3ull, 256, 256, 6,
                  {
                      { 4, 4, 24, 24, Glyph::Circle },     // B
                      { 32, 3, 52, 23, Glyph::Cross },     // A
                      { 60, 3, 80, 23, Glyph::Triangle },  // Y
                      { 89, 3, 109, 23, Glyph::Square },   // X
                      { 130, 3, 155, 35, Glyph::Share },   // BACK
                      { 170, 3, 200, 35, Glyph::Options }, // START
                      { 217, 7, 242, 32, Glyph::Dpad },    // D-pad
                      { 8, 41, 33, 66, Glyph::DpadUD },    // D-pad up/down
                      { 42, 41, 68, 66, Glyph::DpadLR },   // D-pad left/right
                      { 77, 41, 102, 66, Glyph::DpadR },   // D-pad right
                      { 111, 41, 137, 66, Glyph::DpadL },  // D-pad left
                      { 152, 37, 179, 64, Glyph::StickL }, // LS
                      { 186, 37, 213, 64, Glyph::StickR }, // RS
                      { 152, 68, 179, 100, Glyph::StickL3 }, // LS click
                      { 186, 68, 213, 100, Glyph::StickR3 }, // RS click
                      { 2, 88, 35, 102, Glyph::L1 },       // LB
                      { 38, 88, 71, 102, Glyph::R1 },      // RB
                      { 77, 86, 90, 112, Glyph::L2 },      // LT
                      { 97, 86, 111, 112, Glyph::R2 },     // RT
                  }, 0x639EDF169EE7E2FBull },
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

        float Clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }

        float SegmentDistance(float px, float py, float ax, float ay, float bx, float by)
        {
            float vx = bx - ax, vy = by - ay, wx = px - ax, wy = py - ay;
            float t = Clamp01((wx * vx + wy * vy) / (vx * vx + vy * vy));
            float dx = wx - t * vx, dy = wy - t * vy;
            return std::sqrt(dx * dx + dy * dy);
        }

        // Paints `inside(x, y)` (sub-pixel coordinates) inside the spot with 4x4 supersampling.
        template <class F>
        void Fill(Canvas& c, const Spot& s, Rgb color, F&& inside, float alpha = 1.0f)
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
        bool InRoundRect(float px, float py, float x0, float y0, float x1, float y1, float rTop, float rBottom, float grow = 0)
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
        std::vector<float> TextMask(const wchar_t* text, int pixelHeight, int& tw, int& th)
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

        std::vector<float> TextFit(const wchar_t* text, int maxW, int maxH, int& tw, int& th)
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
        void Text(Canvas& c, const wchar_t* text, float cx, float cy, int maxW, int maxH, Rgb color, bool outline = false)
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

        // Face button: dark disc, thin coloured ring, coloured symbol.
        void PaintFace(Canvas& c, const Spot& s)
        {
            float cx = (s.x0 + s.x1 + 1) / 2.0f, cy = (s.y0 + s.y1 + 1) / 2.0f;
            float r = std::min(s.x1 - s.x0 + 1, s.y1 - s.y0 + 1) / 2.0f - 0.2f;
            if (s.round) // keep the artwork around the disc
            {
                for (int y = s.y0; y <= s.y1; y++)
                    for (int x = s.x0; x <= s.x1; x++)
                        if ((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy) < r * r)
                            c.Clear(x, y, x, y);
            }
            else
                c.Clear(s.x0, s.y0, s.x1, s.y1);
            float ring = std::max(1.25f, r * 0.11f), t = std::max(1.5f, r * 0.2f), sym = r * 0.46f;
            Rgb col = s.glyph == Glyph::Cross ? Rgb{ 146, 156, 220 } : s.glyph == Glyph::Circle ? Rgb{ 234, 86, 96 }
                    : s.glyph == Glyph::Square ? Rgb{ 230, 116, 168 } : Rgb{ 40, 200, 176 };
            auto dist = [&](float px, float py) { return std::sqrt((px - cx) * (px - cx) + (py - cy) * (py - cy)); };
            Fill(c, s, kDark, [&](float px, float py) { return dist(px, py) < r; });
            Fill(c, s, col, [&](float px, float py) { float d = dist(px, py); return d < r && d > r - ring; });
            Fill(c, s, col, [&](float px, float py) {
                switch (s.glyph)
                {
                case Glyph::Cross:
                    return SegmentDistance(px, py, cx - sym, cy - sym, cx + sym, cy + sym) < t / 2 ||
                           SegmentDistance(px, py, cx - sym, cy + sym, cx + sym, cy - sym) < t / 2;
                case Glyph::Circle:
                    return std::abs(dist(px, py) - sym * 1.0f) < t / 2;
                case Glyph::Square:
                    return std::abs(std::max(std::abs(px - cx), std::abs(py - cy)) - sym * 0.86f) < t / 2;
                default:
                {
                    float ty = cy + sym * 0.15f;
                    float ax = cx, ay = ty - sym * 1.05f, bx = cx - sym * 1.08f, by = ty + sym * 0.78f, ex = cx + sym * 1.08f, ey = by;
                    return SegmentDistance(px, py, ax, ay, bx, by) < t / 2 || SegmentDistance(px, py, bx, by, ex, ey) < t / 2 ||
                           SegmentDistance(px, py, ex, ey, ax, ay) < t / 2;
                }
                }
            });
        }

        // L1 / R1 (wide pill), L2 / R2 (tall trigger, rounded top): light shape, dark outline and text.
        // L1 / R1: rounded pill filling the box. L2 / R2: trigger about as wide as tall, straight on the
        // inner side, the outer side flaring out towards the bottom (L2 left, R2 right). Light shape, dark
        // outline and dark label.
        void PaintShoulder(Canvas& c, const Spot& s)
        {
            c.Clear(s.x0, s.y0, s.x1, s.y1);
            bool trigger = s.glyph == Glyph::L2 || s.glyph == Glyph::R2;
            float x0 = s.x0 + 1.0f, y0 = s.y0 + 1.0f, x1 = s.x1, y1 = s.y1;
            float w = x1 - x0, h = y1 - y0;
            float rTop = trigger ? w * 0.48f : h * 0.42f, rBottom = trigger ? w * 0.18f : h * 0.30f;
            Fill(c, s, kDark, [&](float px, float py) { return InRoundRect(px, py, x0, y0, x1, y1, rTop, rBottom, 1.0f); });
            Fill(c, s, kLight, [&](float px, float py) { return InRoundRect(px, py, x0, y0, x1, y1, rTop, rBottom); });
            const wchar_t* label = s.glyph == Glyph::L1 ? L"L1" : s.glyph == Glyph::R1 ? L"R1" : s.glyph == Glyph::L2 ? L"L2" : L"R2";
            if (trigger)
                Text(c, label, (x0 + x1) / 2, y1 - h * 0.36f, int(w) - 2, std::max(6, int(w * 0.58f)), kDark);
            else
                Text(c, label, (x0 + x1) / 2, (y0 + y1) / 2, int(w) - 6, int(h) - 5, kDark);
        }

        // OPTIONS / SHARE: caption on top, small vertical pill under it (filled / outlined).
        void PaintMenuButton(Canvas& c, const Spot& s)
        {
            c.Clear(s.x0, s.y0, s.x1, s.y1);
            float cx = (s.x0 + s.x1 + 1) / 2.0f;
            int capH = 9;
            Text(c, s.glyph == Glyph::Share ? L"SHARE" : L"OPTIONS", cx, s.y0 + capH / 2.0f + 0.5f, s.x1 - s.x0 - 1, capH - 2, kBright, true);
            float pw = 9.0f, py0 = s.y0 + capH + 3.0f, py1 = float(s.y1);
            float x0 = cx - pw / 2, x1 = cx + pw / 2;
            Spot body{ s.x0, uint16_t(s.y0 + capH), s.x1, s.y1, s.glyph };
            Fill(c, body, kDark, [&](float px, float py) { return InRoundRect(px, py, x0, py0, x1, py1, pw / 2, pw / 2, 1.0f); });
            if (s.glyph == Glyph::Options)
                Fill(c, body, kLight, [&](float px, float py) { return InRoundRect(px, py, x0, py0, x1, py1, pw / 2, pw / 2); });
            else
                Fill(c, body, kLight, [&](float px, float py) {
                    return InRoundRect(px, py, x0, py0, x1, py1, pw / 2, pw / 2) && !InRoundRect(px, py, x0, py0, x1, py1, pw / 2, pw / 2, -1.4f);
                });
        }

        // Analog stick: light disc, dark inner ring, L / R (L3 / R3 when pressed, with an arrow).
        void PaintStick(Canvas& c, const Spot& s)
        {
            c.Clear(s.x0, s.y0, s.x1, s.y1);
            bool press = s.glyph == Glyph::StickL3 || s.glyph == Glyph::StickR3;
            float w = float(std::min(s.x1 - s.x0 + 1, s.y1 - s.y0 + 1));
            float r = w / 2.0f - 1.2f;
            float cx = (s.x0 + s.x1 + 1) / 2.0f, cy = s.y1 + 1 - w / 2.0f; // disc at the bottom of the box
            auto dist = [&](float px, float py) { return std::sqrt((px - cx) * (px - cx) + (py - cy) * (py - cy)); };
            Fill(c, s, kDark, [&](float px, float py) { return dist(px, py) < r + 1.0f; });
            Fill(c, s, kLight, [&](float px, float py) { return dist(px, py) < r; });
            float ring = std::max(1.2f, r * 0.1f);
            Fill(c, s, kDark, [&](float px, float py) { float d = dist(px, py); return d < r * 0.84f && d > r * 0.84f - ring; });
            bool left = s.glyph == Glyph::StickL || s.glyph == Glyph::StickL3;
            const wchar_t* label = press ? (left ? L"L3" : L"R3") : (left ? L"L" : L"R");
            Text(c, label, cx, cy, int(r * 1.2f), int(r * 0.85f), kDark);
            if (press)
            {
                // Down arrow above the disc ("press").
                float top = float(s.y0), tip = cy - r - 1.5f, half = r * 0.42f;
                Spot arrow{ s.x0, s.y0, s.x1, uint16_t(std::max<int>(s.y0, int(tip) + 1)), s.glyph };
                auto inTri = [&](float px, float py) {
                    if (py < top + 0.5f || py > tip)
                        return false;
                    float k = (tip - py) / std::max(tip - top - 0.5f, 1.0f); // 1 at the top, 0 at the tip
                    return std::abs(px - cx) < half * k + 0.01f;
                };
                Fill(c, arrow, kDark, [&](float px, float py) { return inTri(px, py) || inTri(px - 0.8f, py) || inTri(px + 0.8f, py - 0.8f); });
                Fill(c, arrow, kBright, inTri);
            }
        }

        // D-pad: four arms pointing at the centre; highlighted arms bright, the others dim.
        void PaintDpad(Canvas& c, const Spot& s)
        {
            c.Clear(s.x0, s.y0, s.x1, s.y1);
            float cx = (s.x0 + s.x1 + 1) / 2.0f, cy = (s.y0 + s.y1 + 1) / 2.0f;
            float R = std::min(s.x1 - s.x0 + 1, s.y1 - s.y0 + 1) / 2.0f - 0.8f;
            float a = R * 0.34f, gap = R * 0.07f;
            bool lit[4] = {}; // up, right, down, left
            if (s.glyph == Glyph::DpadUD) lit[0] = lit[2] = true;
            if (s.glyph == Glyph::DpadLR) lit[1] = lit[3] = true;
            if (s.glyph == Glyph::DpadR) lit[1] = true;
            if (s.glyph == Glyph::DpadL) lit[3] = true;
            // Arm along +u (u = distance from the centre, v = across): square end, pointed inner end.
            auto inArm = [&](float u, float v, float grow) {
                float av = std::abs(v);
                if (av > a + grow || u > R + grow)
                    return false;
                return u - gap + grow >= av; // 45-degree point towards the centre
            };
            auto arm = [&](int i, float px, float py, float grow) {
                float dx = px - cx, dy = py - cy;
                float u = i == 0 ? -dy : i == 1 ? dx : i == 2 ? dy : -dx;
                float v = i == 0 || i == 2 ? dx : dy;
                return inArm(u, v, grow);
            };
            Fill(c, s, kDark, [&](float px, float py) {
                for (int i = 0; i < 4; i++)
                    if (arm(i, px, py, 1.0f))
                        return true;
                return false;
            });
            for (int i = 0; i < 4; i++)
                Fill(c, s, lit[i] ? kBright : kDim, [&](float px, float py) { return arm(i, px, py, 0.0f); });
        }

        // Signed distances (pixels; < 0 inside).
        float SdRoundRect(float px, float py, float cx, float cy, float hw, float hh, float r)
        {
            float qx = std::abs(px - cx) - hw + r, qy = std::abs(py - cy) - hh + r;
            float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
            return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
        }
        float SdCapsule(float px, float py, float ax, float ay, float bx, float by, float r)
        {
            return SegmentDistance(px, py, ax, ay, bx, by) - r;
        }

        // DualShock 4 seen from the front, drawn over the Xbox 360 controller picture.
        void PaintPad(Canvas& c, const Spot& outer)
        {
            c.Clear(outer.x0, outer.y0, outer.x1, outer.y1);
            Spot s = outer;
            bool glow = outer.glyph == Glyph::PadGlow;
            if (glow)
            {
                uint16_t m = uint16_t(std::max(3.0f, (outer.x1 - outer.x0 + 1) * 0.045f));
                s.x0 += m, s.y0 += m, s.x1 -= m, s.y1 -= m;
            }
            float w = float(s.x1 - s.x0 + 1), h = float(s.y1 - s.y0 + 1);
            float X = float(s.x0), Y = float(s.y0);
            auto P = [&](float u, float v) { return std::pair<float, float>(X + u * w, Y + v * h); };
            auto body = [&](float px, float py) {
                auto [cx, cy] = P(0.5f, 0.36f);
                float d = SdRoundRect(px, py, cx, cy, w * 0.40f, h * 0.24f, h * 0.16f);
                auto [lax, lay] = P(0.24f, 0.42f);
                auto [lbx, lby] = P(0.15f, 0.84f);
                auto [rax, ray] = P(0.76f, 0.42f);
                auto [rbx, rby] = P(0.85f, 0.84f);
                d = std::min(d, SdCapsule(px, py, lax, lay, lbx, lby, w * 0.115f));
                d = std::min(d, SdCapsule(px, py, rax, ray, rbx, rby, w * 0.115f));
                auto [mx, my] = P(0.5f, 0.56f);
                d = std::min(d, SdRoundRect(px, py, mx, my, w * 0.24f, h * 0.15f, h * 0.08f));
                return d;
            };
            float line = std::max(1.0f, w * 0.012f);
            if (glow)
            {
                // Soft red halo, as on the Xbox picture it replaces.
                float reach = float(s.x0 - outer.x0);
                for (int i = 4; i >= 1; i--)
                {
                    float d = reach * i / 4.0f;
                    Fill(c, outer, Rgb{ 230, 30, 30 }, [&](float px, float py) { return body(px, py) < d; }, 0.28f);
                }
            }
            Fill(c, s, kDark, [&](float px, float py) { return body(px, py) < line; });
            Fill(c, s, Rgb{ 214, 220, 230 }, [&](float px, float py) { return body(px, py) < 0; });
            // Touchpad, light bar line, SHARE / OPTIONS, PS button.
            auto [tx, ty] = P(0.5f, 0.27f);
            Fill(c, s, Rgb{ 70, 78, 94 }, [&](float px, float py) { return SdRoundRect(px, py, tx, ty, w * 0.15f, h * 0.13f, h * 0.03f) < 0; });
            for (float u : { 0.31f, 0.69f })
            {
                auto [ox, oy] = P(u, 0.19f);
                Fill(c, s, kDark, [&](float px, float py) { return SdRoundRect(px, py, ox, oy, w * 0.012f + 0.5f, h * 0.04f, w * 0.012f) < 0; });
            }
            auto [gx, gy] = P(0.5f, 0.52f);
            Fill(c, s, kDark, [&](float px, float py) { return std::hypot(px - gx, py - gy) < w * 0.028f + 0.4f; });
            // D-pad.
            auto [dx, dy] = P(0.21f, 0.34f);
            float arm = w * 0.06f, thick = w * 0.022f + 0.4f;
            Fill(c, s, Rgb{ 84, 92, 108 }, [&](float px, float py) {
                return SdRoundRect(px, py, dx, dy, arm, thick, 0.5f) < 0 || SdRoundRect(px, py, dx, dy, thick, arm, 0.5f) < 0;
            });
            // Face buttons: triangle up, circle right, cross down, square left.
            auto [fx, fy] = P(0.79f, 0.34f);
            float off = w * 0.062f, br = w * 0.026f + 0.4f, sym = br * 0.55f, st = std::max(0.8f, br * 0.3f);
            struct F { float ox, oy; Rgb col; int kind; };
            const F faces[4] = { { 0, -off, Rgb{ 40, 200, 176 }, 3 }, { off, 0, Rgb{ 234, 86, 96 }, 1 },
                                 { 0, off, Rgb{ 146, 156, 220 }, 0 }, { -off, 0, Rgb{ 230, 116, 168 }, 2 } };
            for (const F& f : faces)
            {
                float bx = fx + f.ox, by = fy + f.oy;
                Fill(c, s, kDark, [&](float px, float py) { return std::hypot(px - bx, py - by) < br; });
                Fill(c, s, f.col, [&](float px, float py) {
                    float qx = px - bx, qy = py - by;
                    if (w < 120) // too small for symbols: coloured dot
                        return std::hypot(qx, qy) < br * 0.5f;
                    switch (f.kind)
                    {
                    case 0: return SegmentDistance(qx, qy, -sym, -sym, sym, sym) < st || SegmentDistance(qx, qy, -sym, sym, sym, -sym) < st;
                    case 1: return std::abs(std::hypot(qx, qy) - sym) < st;
                    case 2: return std::abs(std::max(std::abs(qx), std::abs(qy)) - sym * 0.85f) < st;
                    default:
                        return SegmentDistance(qx, qy, 0, -sym, -sym, sym * 0.75f) < st || SegmentDistance(qx, qy, -sym, sym * 0.75f, sym, sym * 0.75f) < st ||
                               SegmentDistance(qx, qy, sym, sym * 0.75f, 0, -sym) < st;
                    }
                });
            }
            // Sticks.
            for (float u : { 0.36f, 0.64f })
            {
                auto [sx, sy] = P(u, 0.6f);
                float sr = w * 0.075f;
                Fill(c, s, kDark, [&](float px, float py) { return std::hypot(px - sx, py - sy) < sr + line; });
                Fill(c, s, Rgb{ 58, 64, 78 }, [&](float px, float py) { return std::hypot(px - sx, py - sy) < sr; });
                Fill(c, s, Rgb{ 92, 100, 118 }, [&](float px, float py) { float d = std::hypot(px - sx, py - sy); return d < sr * 0.72f && d > sr * 0.72f - line * 1.2f; });
            }
        }

        // The game's BACK/START glyphs are taller than their caption; the face buttons etc. use the
        // whole box.
        void Paint(Canvas& c, const Spot& s)
        {
            switch (s.glyph)
            {
            case Glyph::Cross: case Glyph::Circle: case Glyph::Square: case Glyph::Triangle: PaintFace(c, s); break;
            case Glyph::L1: case Glyph::R1: case Glyph::L2: case Glyph::R2: PaintShoulder(c, s); break;
            case Glyph::Share: case Glyph::Options: PaintMenuButton(c, s); break;
            case Glyph::StickL: case Glyph::StickR: case Glyph::StickL3: case Glyph::StickR3: PaintStick(c, s); break;
            case Glyph::Pad: case Glyph::PadGlow: PaintPad(c, s); break;
            case Glyph::Erase: c.Clear(s.x0, s.y0, s.x1, s.y1); break;
            case Glyph::LabelL:
                // Only the letters and their outline: the faint glow around them stays.
                for (int y = s.y0; y <= std::min<int>(s.y1, int(c.h) - 1); y++)
                    for (int x = s.x0; x <= std::min<int>(s.x1, int(c.w) - 1); x++)
                    {
                        uint8_t* q = &c.px[(size_t(y) * c.w + x) * 4];
                        if (c.map[3] < 0 || q[c.map[3]] > 40)
                            memset(q, 0, 4);
                    }
                Text(c, L"L", (s.x0 + s.x1 + 1) / 2.0f, (s.y0 + s.y1 + 1) / 2.0f, s.x1 - s.x0 - 3, s.y1 - s.y0 - 3, kBright, true);
                break;
            default: PaintDpad(c, s); break;
            }
        }

        std::atomic<int> s_iconSetting{ -1 };
        std::atomic<uint64_t> s_iconSettingAt{ 0 };
    }

    bool IsIconTexture(uint64_t hash) { return Find(hash) != nullptr; }

    namespace
    {
        std::mutex s_pixelsMutex;
        std::unordered_map<uint64_t, uint64_t> s_pixels; // pixel hash -> table hash (learned this run)
    }

    bool IsAtlasSize(uint32_t w, uint32_t h, uint32_t guestFormat)
    {
        for (const IconTexture& t : Table())
            if (t.w == w && t.h == h && t.format == guestFormat)
                return true;
        return false;
    }

    void NotePixels(uint64_t hash, uint64_t pixels)
    {
        const IconTexture* t = Find(hash);
        if (!t)
            return;
        std::lock_guard lock(s_pixelsMutex);
        if (s_pixels.emplace(pixels, hash).second && t->pixels != pixels)
            LOGI("[icons] texture %016llX: pixels %016llX", (unsigned long long)hash, (unsigned long long)pixels);
    }

    uint64_t FindByPixels(uint64_t pixels)
    {
        for (const IconTexture& t : Table())
            if (t.pixels && t.pixels == pixels)
                return t.hash;
        std::lock_guard lock(s_pixelsMutex);
        auto it = s_pixels.find(pixels);
        return it == s_pixels.end() ? 0 : it->second;
    }

    void ReloadSettings() { s_iconSetting = -1; }

    bool PlayStationActive()
    {
        uint64_t now = GetTickCount64();
        if (s_iconSetting < 0 || now - s_iconSettingAt > 2000) // settings.ini may change (launcher / in-game menu)
        {
            s_iconSetting = vestroia::LoadSettings().icons;
            s_iconSettingAt = now;
        }
        int setting = s_iconSetting;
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
            Paint(c, s);
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            LOGI("[icons] PlayStation button icons painted into texture %016llX", (unsigned long long)hash);
        }
        return true;
    }
}
