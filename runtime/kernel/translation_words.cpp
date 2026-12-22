// Project Vestroia - the words that are part of the menu images, in Portuguese (see translation.h). Nothing here is a
// game image: each word is written with the font of the player's own copy, in the colours, edge and glow measured on
// the word that was there.
#include "translation.h"
#include "translation_texture.h"
#include "../gpu/sharp_words.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <thread>

namespace rt::translation
{
    namespace
    {
        constexpr float kPi = 3.14159265f;

        enum class Ink : uint8_t { White, Black, Light, Colour, Solid }; // how the inside of the letters is told from edge and glow
        enum class Align : uint8_t { Centre, Left, Right };
        enum class Face : uint8_t { Text, Title, Battle }; // the two fonts of the game; the letters of the battle words

        struct Words
        {
            const char* file; // spani/<...>
            uint8_t texture, textures;
            uint16_t width, height;       // of the texture
            int16_t left, top, right, bottom; // the area to write again: the old word with its glow, nothing else
            const char16_t* text;         // \n = another line
            float slant = 0;              // pixels to the right per pixel up
            Ink ink = Ink::White;
            Align align = Align::Centre;
            // Top of the capitals, baseline and distance between lines. 0: as in the old word (capitals only).
            int16_t capTop = 0, baseline = 0, pitch = 0;
            float wide = 1, bold = 0.1f;  // width of the letters; extra thickness in pixels
            Pixel colour{};               // Ink::Colour, Ink::Light
            bool shade = false;           // the colour changes from top to bottom or from left to right
            bool backdrop = false;        // on a drawing that changes from top to bottom: kept behind the new word
            float tile = 0;               // on a tile with leaning sides (pixels to the right per pixel up): rebuilt behind it
            bool layers = false;          // the colour changes with the row and with the depth in the letter (rims)
            Face face = Face::Text;
        };

#include "translation_words.inc"

        // Weight of a pixel at distance t, for smooth reading between pixels (cubic B-spline / Catmull-Rom mix, "Mitchell").
        float Cubic(float t)
        {
            t = std::abs(t);
            return t < 1 ? (7 * t * t * t - 12 * t * t + 16.f / 3) / 6 : t < 2 ? (-7.f / 3 * t * t * t + 12 * t * t - 20 * t + 32.f / 3) / 6 : 0.f;
        }

        // Letters in square cells. font_a_01 (titles, cells of 23 pixels), font_b_01 (texts, 32), and the one made with the
        // letters of the battle words (LoadBattle). The first cell of the two fonts with a drawing is '!'.
        struct Font
        {
            static constexpr int kLargest = 112;
            int width = 1024, size = 32, columns = 32;
            std::vector<float> ink;
            struct Glyph { int left = 0, right = -1; };
            std::array<Glyph, 256> glyphs{};
            std::vector<uint8_t> flat; // 1: no ink around, 2: only ink around, 0: an edge is near
            int capTop = 0, baseline = 0; // rows in the cell

            static int Cell(int c) { return c - 3; }
            float* Pixel(int cell, int x, int y) { return &ink[size_t((cell / columns) * size + y) * width + (cell % columns) * size + x]; }
            float At(int cell, int x, int y) const
            {
                if (x < 0 || y < 0 || x >= size || y >= size)
                    return 0;
                return ink[size_t((cell / columns) * size + y) * width + (cell % columns) * size + x];
            }
            float Sample(int cell, float x, float y) const
            {
                const int ix = int(std::floor(x)), iy = int(std::floor(y));
                float wx[4], sum = 0;
                for (int i = 0; i < 4; i++)
                    wx[i] = Cubic(x - ix - (i - 1));
                if (ix >= 1 && iy >= 1 && ix + 2 < size && iy + 2 < size)
                {
                    const float* row = &ink[size_t((cell / columns) * size + iy - 1) * width + (cell % columns) * size + ix - 1];
                    for (int j = -1; j <= 2; j++, row += width)
                        sum += (row[0] * wx[0] + row[1] * wx[1] + row[2] * wx[2] + row[3] * wx[3]) * Cubic(y - iy - j);
                    return sum;
                }
                for (int j = -1; j <= 2; j++)
                {
                    const float wy = Cubic(y - iy - j);
                    for (int i = -1; i <= 2; i++)
                        sum += At(cell, ix + i, iy + j) * wx[i + 1] * wy;
                }
                return sum;
            }
            void FindFlat()
            {
                constexpr int kAround = 4;
                const int rows = int(ink.size() / width);
                std::vector<uint8_t> some(ink.size()), part(ink.size()); // ink, and not full
                auto spread = [&](std::vector<uint8_t>& v) {
                    const std::vector<uint8_t> from = v;
                    std::vector<uint8_t> wide(v.size());
                    for (int y = 0; y < rows; y++)
                        for (int x = 0; x < width; x++)
                            if (from[size_t(y) * width + x])
                                for (int i = std::max(0, x - kAround); i <= std::min(width - 1, x + kAround); i++)
                                    wide[size_t(y) * width + i] = 1;
                    std::fill(v.begin(), v.end(), uint8_t(0));
                    for (int y = 0; y < rows; y++)
                        for (int j = std::max(0, y - kAround); j <= std::min(rows - 1, y + kAround); j++)
                            for (int x = 0; x < width; x++)
                                v[size_t(y) * width + x] |= wide[size_t(j) * width + x];
                };
                for (size_t i = 0; i < ink.size(); i++)
                    some[i] = ink[i] > 0.01f;
                spread(some);
                for (size_t i = 0; i < ink.size(); i++)
                    part[i] = some[i] && ink[i] < 0.99f;
                spread(part);
                flat.resize(ink.size());
                for (size_t i = 0; i < flat.size(); i++)
                    flat[i] = !some[i] ? 1 : !part[i] ? 2 : 0;
            }
            void FindEdges(int c)
            {
                Glyph& g = glyphs[size_t(c)];
                g = { size, -1 };
                for (int x = 0; x < size; x++)
                    for (int y = 0; y < size; y++)
                        if (At(Cell(c), x, y) > 0.4f)
                        {
                            g.left = std::min(g.left, x);
                            g.right = std::max(g.right, x);
                        }
            }
        };

        bool LoadFont(const std::vector<uint8_t>& file, Face face, Font& font)
        {
            // Header: pairs of size and offset. The first pair is the "PAR" of font_a_01 and the third the one of
            // font_b_01; their textures have a shorter header than the ones in the menus (description at +28).
            if (file.size() < 0x200000)
                return false;
            if (face == Face::Title)
            {
                font.size = 23;
                font.columns = 44;
            }
            const size_t at = face == Face::Title ? 4 : 20;
            const size_t par = size_t(file[at]) << 24 | file[at + 1] << 16 | file[at + 2] << 8 | file[at + 3];
            if (par + 0x100 > file.size() || memcmp(&file[par], "PAR\2", 4) != 0 || file[par + 0x9F] != 2
                || (file[par + 0xA3] & 63) != 20)
                return false;
            const size_t xtx = par + 0x80 - 16;
            constexpr int kRows = 256; // of the texture, with the letters used here
            font.ink.resize(size_t(font.width) * kRows);
            for (int y = 0; y < kRows; y++)
                for (int x = 0; x < font.width; x++)
                    font.ink[size_t(y) * font.width + x] = ReadPixel(file, xtx, uint32_t(x), uint32_t(y)).a / 255.f;
            for (int c = '!'; c < 256; c++)
                font.FindEdges(c);
            font.capTop = font.size;
            for (int y = 0; y < font.size; y++)
                for (int x = 0; x < font.size; x++)
                    if (font.At(Font::Cell('H'), x, y) > 0.5f)
                    {
                        font.capTop = std::min(font.capTop, y);
                        font.baseline = std::max(font.baseline, y + 1);
                    }
            font.FindFlat();
            return font.baseline - font.capTop >= 10;
        }

        struct Colour4 { float r = 0, g = 0, b = 0, a = 0; }; // colours multiplied by a

        struct Area
        {
            int w, h;
            std::vector<float> ink;      // 0-1
            std::vector<float> distance; // to the nearest ink, up to kReach
            std::vector<float> angle;    // direction of that ink
        };
        constexpr int kReach = 16, kBins = kReach * 2, kDirections = 8; // distances in pixels of the game's image
        constexpr int kDepths = 16; // inside the letters, half a pixel each

        // Distance and direction of the nearest ink, by passing it from neighbour to neighbour (8SSEDT). `scale`: pixels
        // of the area per pixel of the game's image.
        void Measure(Area& a, int scale)
        {
            struct From { int16_t x = 0, y = 0; float d = 1e9f; };
            std::vector<From> from(a.ink.size());
            for (size_t i = 0; i < from.size(); i++)
                if (a.ink[i] > 0.02f)
                    from[i].d = std::max(0.5f - a.ink[i], 0.f); // partly covered = a border that much farther: no steps in edge and glow
            auto take = [&](int x, int y, int dx, int dy) {
                From& own = from[size_t(y) * a.w + x];
                if (own.d <= 0) // on the ink already
                    return;
                const int nx = x + dx, ny = y + dy;
                if (nx < 0 || ny < 0 || nx >= a.w || ny >= a.h)
                    return;
                const From& n = from[size_t(ny) * a.w + nx];
                if (n.d >= 1e9f)
                    return;
                const int fx = n.x + dx, fy = n.y + dy;
                const float ink = a.ink[size_t(y + fy) * a.w + x + fx];
                const float d = std::sqrt(float(fx * fx + fy * fy)) + 0.5f - ink;
                if (d < own.d)
                    own = { int16_t(fx), int16_t(fy), std::max(d, 0.f) };
            };
            for (int y = 0; y < a.h; y++)
            {
                for (int x = 0; x < a.w; x++)
                {
                    take(x, y, -1, 0);
                    take(x, y, 0, -1);
                    take(x, y, -1, -1);
                    take(x, y, 1, -1);
                }
                for (int x = a.w - 1; x >= 0; x--)
                    take(x, y, 1, 0);
            }
            for (int y = a.h - 1; y >= 0; y--)
            {
                for (int x = a.w - 1; x >= 0; x--)
                {
                    take(x, y, 1, 0);
                    take(x, y, 0, 1);
                    take(x, y, -1, 1);
                    take(x, y, 1, 1);
                }
                for (int x = 0; x < a.w; x++)
                    take(x, y, -1, 0);
            }
            a.distance.resize(from.size());
            a.angle.resize(from.size());
            for (size_t i = 0; i < from.size(); i++)
            {
                a.distance[i] = std::min(from[i].d / scale, float(kReach));
                a.angle[i] = a.distance[i] < kReach ? std::atan2(float(from[i].y), float(from[i].x)) : 0.f;
            }
            if (scale > 1) // the edge is known by pixels: without this, a rim along a leaning side looks like a rope
                for (int pass = 0; pass < 4; pass++)
                {
                    const std::vector<float> old = a.distance;
                    const size_t step = pass % 2 ? size_t(a.w) : 1;
                    for (size_t i = step; i + step < old.size(); i++)
                        if (old[i] < kReach && old[i] > 0)
                            a.distance[i] = old[i] / 2 + (old[i - step] + old[i + step]) / 4;
                }
        }

        // The same towards the outside of the letters.
        Area Inside(const Area& a, int scale)
        {
            Area in{ a.w, a.h, a.ink };
            for (float& i : in.ink)
                i = 1 - i;
            Measure(in, scale);
            return in;
        }

        // What surrounds the letters: colour by distance and direction (shadows go to one side).
        struct Style
        {
            std::array<std::array<Colour4, kBins>, kDirections> around{};
            Colour4 back; // far from any letter
            std::vector<Colour4> backdrop; // the same, by row (Words::backdrop) or by pixel (Words::tile)
            std::vector<Colour4> rows, columns; // inside, by position in the word
            Colour4 inside;
            std::vector<std::array<Colour4, kDepths>> layers; // by row and depth (Words::layers)

            Colour4 Around(float distance, float angle) const
            {
                const float b = std::clamp(distance * 2 - 1, 0.f, kBins - 1.001f);
                const float d = (angle + kPi) / (2 * kPi) * kDirections;
                const int b0 = int(b), d0 = int(d) % kDirections, d1 = (d0 + 1) % kDirections;
                const float fb = b - b0, fd = d - std::floor(d);
                Colour4 out;
                auto add = [&](const Colour4& c, float w) { out.r += c.r * w; out.g += c.g * w; out.b += c.b * w; out.a += c.a * w; };
                add(around[d0][b0], (1 - fb) * (1 - fd));
                add(around[d0][b0 + 1], fb * (1 - fd));
                add(around[d1][b0], (1 - fb) * fd);
                add(around[d1][b0 + 1], fb * fd);
                return out;
            }
        };

        float InkOf(const Words& w, Pixel p)
        {
            const float a = p.a / 255.f;
            if (w.ink == Ink::White) // colour.a: how solid it has to be, when there is a white glow too
                return (w.colour.a ? std::clamp((p.a - w.colour.a) / 30.f, 0.f, 1.f) : a) * std::clamp((std::min({ p.r, p.g, p.b }) - 150) / 80.f, 0.f, 1.f);
            if (w.ink == Ink::Black)
                return a * std::clamp((110 - std::max({ p.r, p.g, p.b })) / 80.f, 0.f, 1.f);
            if (w.ink == Ink::Light) // any colour on a dark edge; colour.a: how bright that edge may be
                return a * std::clamp((std::max({ p.r, p.g, p.b }) - (w.colour.a ? w.colour.a : 70)) / 40.f, 0.f, 1.f);
            if (w.ink == Ink::Solid) // any colour, on a glow that lets the picture behind show
                return std::clamp((p.a - 205) / 40.f, 0.f, 1.f);
            const float d = std::hypot(float(p.r - w.colour.r), float(p.g - w.colour.g), float(p.b - w.colour.b));
            return a * std::clamp((w.colour.a - d) / 40.f, 0.f, 1.f); // colour.a: how far it may be
        }

        struct Box { int left = 1 << 20, top = 1 << 20, right = -1, bottom = -1; };

        Style Learn(const Words& w, const Area& old, const std::vector<Pixel>& px)
        {
            Style s;
            struct Mean
            {
                Colour4 sum;
                float n = 0;
                void Add(Pixel p)
                {
                    const float a = p.a / 255.f;
                    sum.r += p.r * a;
                    sum.g += p.g * a;
                    sum.b += p.b * a;
                    sum.a += a;
                    n++;
                }
                Colour4 Get() const { return n ? Colour4{ sum.r / n, sum.g / n, sum.b / n, sum.a / n } : Colour4{}; }
            };
            Mean back, border, inside;
            std::vector<Mean> behind(size_t(old.h));
            std::array<std::array<Mean, kBins>, kDirections> around;
            std::array<Mean, kBins> all;
            std::vector<Mean> rows(size_t(old.h)), columns(size_t(old.w));
            for (int y = 0; y < old.h; y++)
                for (int x = 0; x < old.w; x++)
                {
                    const size_t at = size_t(y) * old.w + x;
                    const Pixel p = px[at];
                    if (x == 0 || y == 0 || x == old.w - 1 || y == old.h - 1)
                    {
                        border.Add(p);
                        if (old.distance[at] >= 6) // not the glow of a word that touches the side of the area
                            back.Add(p);
                    }
                    if (w.backdrop && old.distance[at] >= 6.5f)
                        behind[size_t(y)].Add(p);
                    if (old.ink[at] > 0.9f)
                    {
                        inside.Add(p);
                        rows[size_t(y)].Add(p);
                        columns[size_t(x)].Add(p);
                    }
                    if (old.ink[at] > 0.04f || old.distance[at] >= kReach)
                        continue;
                    const int bin = std::clamp(int(std::lround(old.distance[at] * 2 - 1)), 0, kBins - 1);
                    const int dir = int(std::lround((old.angle[at] + kPi) / (2 * kPi) * kDirections)) % kDirections;
                    around[size_t(dir)][size_t(bin)].Add(p);
                    all[size_t(bin)].Add(p);
                }
            s.back = back.n ? back.Get() : border.Get();
            s.inside = inside.Get();
            auto fill = [](auto& list, auto& out) { // smooth; holes take the nearest measure
                const int n = int(list.size()), reach = n > 100 ? 10 : 1;
                const auto raw = list;
                for (int i = 0; i < n; i++)
                    for (int k = -reach; k <= reach; k++)
                        if (k != 0 && i + k >= 0 && i + k < n)
                        {
                            const auto& o = raw[size_t(i + k)];
                            auto& m = list[size_t(i)];
                            m.sum = { m.sum.r + o.sum.r, m.sum.g + o.sum.g, m.sum.b + o.sum.b, m.sum.a + o.sum.a };
                            m.n += o.n;
                        }
                out.resize(size_t(n));
                for (int i = 0; i < n; i++)
                    for (int k = 0; k < n; k++)
                    {
                        const int j = i - k >= 0 && list[size_t(i - k)].n ? i - k : i + k < n && list[size_t(i + k)].n ? i + k : -1;
                        if (j < 0)
                            continue;
                        out[size_t(i)] = list[size_t(j)].Get();
                        break;
                    }
            };
            if (w.backdrop)
            {
                // Rows with no free pixel: between the nearest ones that have some.
                s.backdrop.resize(size_t(old.h), s.back);
                for (int y = 0; y < old.h; y++)
                {
                    int up = y, down = y;
                    while (up >= 0 && !behind[size_t(up)].n)
                        up--;
                    while (down < old.h && !behind[size_t(down)].n)
                        down++;
                    if (up < 0 && down >= old.h)
                        continue;
                    const Colour4 a = behind[size_t(up < 0 ? down : up)].Get(), b = behind[size_t(down >= old.h ? up : down)].Get();
                    const float t = up >= 0 && down < old.h && down > up ? float(y - up) / (down - up) : 0.f;
                    s.backdrop[size_t(y)] = { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t };
                }
            }
            if (w.tile != 0)
            {
                // Under the old word and its glow: between the nearest clean pixels above and below, along the sides.
                constexpr float kClean = 4.5f;
                s.backdrop.resize(px.size());
                auto look = [&](int x, int y, int step, Colour4& c) { // rows to the clean pixel, 0: none
                    for (int k = 1; y + k * step >= 0 && y + k * step < old.h; k++)
                    {
                        const int nx = std::clamp(int(std::lround(x - k * step * w.tile)), 0, old.w - 1);
                        const size_t at = size_t(y + k * step) * old.w + nx;
                        if (old.distance[at] < kClean)
                            continue;
                        Mean m;
                        m.Add(px[at]);
                        c = m.Get();
                        return k;
                    }
                    return 0;
                };
                for (int y = 0; y < old.h; y++)
                    for (int x = 0; x < old.w; x++)
                    {
                        const size_t at = size_t(y) * old.w + x;
                        Mean own;
                        own.Add(px[at]);
                        Colour4 a = own.Get(), b = a;
                        if (old.distance[at] < kClean)
                        {
                            const int up = look(x, y, -1, a), down = look(x, y, 1, b);
                            if (!up && !down)
                                a = b = s.back;
                            else if (!up)
                                a = b;
                            else if (down)
                            {
                                const float t = float(up) / (up + down);
                                a = { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t };
                            }
                        }
                        s.backdrop[at] = a;
                    }
            }
            if (w.shade)
            {
                fill(rows, s.rows);
                fill(columns, s.columns);
            }
            if (w.layers)
            {
                const Area in = Inside(old, 1);
                std::vector<std::array<Mean, kDepths>> depths(size_t(old.h));
                for (size_t at = 0; at < px.size(); at++)
                    if (old.ink[at] > 0.9f)
                        for (int k = -1; k <= 1; k++) // with the rows next to it: the edges of the letters are not even
                        {
                            const int y = int(at / old.w) + k, d = std::clamp(int(std::lround(in.distance[at] * 2)) - 1, 0, kDepths - 1);
                            if (y >= 0 && y < old.h)
                                depths[size_t(y)][size_t(d)].Add(px[at]);
                        }
                s.layers.resize(size_t(old.h));
                const int reach = old.h;
                for (int y = 0; y < old.h; y++)
                    for (int d = 0; d < kDepths; d++)
                    {
                        // All the measures, the near ones first: smooth, and without holes. Deep inside, where a letter
                        // thicker than the old ones has no measure, the row counts more than the depth.
                        auto deep = [](int at) { return 4 * (1 - std::exp(-at / 4.f)); };
                        Colour4 sum;
                        float all = 0;
                        for (int oy = std::max(0, y - reach); oy <= std::min(old.h - 1, y + reach); oy++)
                            for (int od = 0; od < kDepths; od++)
                                if (const Mean& m = depths[size_t(oy)][size_t(od)]; m.n >= 3)
                                {
                                    const float far = 0.3f + (oy - y) * (oy - y) / 8.f + 2.f * (deep(od) - deep(d)) * (deep(od) - deep(d));
                                    const float part = std::min(m.n, 20.f) / (far * far * far);
                                    const Colour4 c = m.Get();
                                    sum = { sum.r + c.r * part, sum.g + c.g * part, sum.b + c.b * part, sum.a + c.a * part };
                                    all += part;
                                }
                        s.layers[size_t(y)][size_t(d)] = all > 0 ? Colour4{ sum.r / all, sum.g / all, sum.b / all, sum.a / all } : s.inside;
                    }
            }
            // The last distance with a measure: from there on, the background.
            for (int d = 0; d < kDirections; d++)
            {
                Colour4 last = s.back;
                for (int b = kBins - 1; b >= 0; b--)
                {
                    const Mean& own = around[size_t(d)][size_t(b)];
                    if (own.n >= 3)
                        last = own.Get();
                    else if (all[size_t(b)].n >= 3)
                        last = all[size_t(b)].Get();
                    s.around[size_t(d)][size_t(b)] = last;
                }
            }
            return s;
        }

        // Space between two letters, in pixels of the font: the same at their closest point, so that "LV" or "AT" do not
        // look apart.
        float Gap(const Font& font, char16_t a, char16_t b)
        {
            const float unit = (font.baseline - font.capTop) / 17.f; // made for the font of the texts
            const float gap = 1.6f * unit, most = 5.f * unit;
            const int near = int(2 * unit);
            if (a >= 256 || b >= 256 || a == u' ' || b == u' ' || font.glyphs[a].right < 0 || font.glyphs[b].right < 0)
                return 0;
            std::array<int, Font::kLargest> right, left; // empty columns on each side of the letter's box
            right.fill(font.size);
            left.fill(font.size);
            for (int y = 0; y < font.size; y++)
                for (int x = 0; x < font.size; x++)
                {
                    if (font.At(Font::Cell(a), x, y) > 0.4f)
                        right[size_t(y)] = std::min(right[size_t(y)], font.glyphs[a].right - x);
                    if (font.At(Font::Cell(b), x, y) > 0.4f)
                        left[size_t(y)] = std::min(left[size_t(y)], x - font.glyphs[b].left);
                }
            int closest = font.size;
            for (int y = 0; y < font.size; y++)
                for (int k = std::max(0, y - near); k <= std::min(font.size - 1, y + near); k++)
                    closest = std::min(closest, right[size_t(y)] + left[size_t(k)]);
            return gap - std::min(float(closest), most);
        }

        // Writes the text into `ink`. Everything comes in pixels of the game's image.
        void Write(const Words& w, const Font& font, Area& out, const Box& old, int capTop, int baseline, int scale)
        {
            const float size = scale * float(baseline - capTop) / float(font.baseline - font.capTop);
            const float space = 8.f * (font.baseline - font.capTop) / 17.f; // in pixels of the font
            const std::u16string_view all = w.text;
            int line = 0;
            for (size_t from = 0; from <= all.size(); line++)
            {
                const size_t to = std::min(all.find(u'\n', from), all.size());
                const std::u16string_view text = all.substr(from, to - from);
                from = to + 1;
                float width = 0;
                std::vector<float> gaps(text.size()); // before each letter
                for (size_t i = 0; i < text.size(); i++)
                {
                    const char16_t c = text[i];
                    gaps[i] = i ? Gap(font, text[i - 1], c) : 0;
                    width += gaps[i] + (c == u' ' ? space : c < 256 ? float(font.glyphs[c].right - font.glyphs[c].left + 1) : 0);
                }
                const float lean = w.slant * (baseline - capTop) * scale, margin = 4.f * scale, room = out.w - 2 * margin;
                float sx = size * w.wide;
                if (width * sx + lean > room)
                    sx = (room - lean) / width;
                const float total = width * sx + lean;
                const float first = float(old.left * scale), last = float((old.right + 1) * scale);
                float x = w.align == Align::Left ? first : w.align == Align::Right ? last - total : (first + last - total) / 2;
                x = std::clamp(x, margin, std::max(margin, out.w - margin - total));
                const float bottom = float((baseline + line * w.pitch) * scale);
                for (size_t i = 0; i < text.size(); i++)
                {
                    const char16_t c = text[i];
                    x += gaps[i] * sx;
                    if (c == u' ')
                    {
                        x += space * sx;
                        continue;
                    }
                    if (c >= 256 || font.glyphs[c].right < 0)
                        continue;
                    const Font::Glyph g = font.glyphs[c];
                    const int cell = Font::Cell(c);
                    const float edge = std::min(sx, size) * 2.5f;
                    const bool close = std::min(sx, size) > 0.3f; // the points of a pixel are near each other in the font
                    const int points = std::min(sx, size) > 0.8f ? 2 : 4;
                    for (int py = 0; py < out.h; py++)
                    {
                        const float up = bottom - (py + 0.5f);
                        const float gy = font.baseline - up / size - 0.5f;
                        if (gy < -2 || gy > font.size + 1)
                            continue;
                        const float start = x + w.slant * up;
                        for (int px = std::max(0, int(start - 2 * sx)); px < out.w; px++)
                        {
                            const float gx = (px + 0.5f - start) / sx + g.left - 0.5f;
                            if (gx > g.right + 3)
                                break;
                            // Far from any edge all the points are the same: no need to read them.
                            const int ix = int(std::floor(gx)), iy = int(std::floor(gy));
                            const int flat = close && ix >= 0 && iy >= 0 && ix < font.size && iy < font.size
                                                 ? font.flat[size_t((cell / font.columns) * font.size + iy) * font.width + (cell % font.columns) * font.size + ix] : 0;
                            if (flat == 1)
                                continue;
                            float v = flat == 2 ? 1.f : 0.f; // mean of the points of the pixel
                            for (int k = 0; k < points * points && flat == 0; k++)
                            {
                                const float dx = (k % points + 0.5f) / points - 0.5f, dy = (k / points + 0.5f) / points - 0.5f;
                                const float f = font.Sample(cell, gx + (dx + w.slant * dy) / sx, gy + dy / size);
                                v += std::clamp((f - 0.5f) * edge + 0.5f + w.bold * scale, 0.f, 1.f) / (points * points);
                            }
                            float& ink = out.ink[size_t(py) * out.w + px];
                            ink = std::max(ink, v);
                        }
                    }
                    x += (g.right - g.left + 1) * sx;
                }
            }
        }

        // The area with the new word, at `scale` times its size.
        std::vector<Pixel> Draw(const Words& w, const Font& font, const Style& style, const Box& old, int capTop, int baseline, int scale)
        {
            Area now{ (w.right - w.left) * scale, (w.bottom - w.top) * scale };
            now.ink.assign(size_t(now.w) * now.h, 0.f);
            Write(w, font, now, old, capTop, baseline, scale);
            Measure(now, scale);
            int left = now.w, right = 0; // of the new word, to spread the shades of the old one over it
            for (size_t i = 0; i < now.ink.size(); i++)
                if (now.ink[i] > 0.5f)
                {
                    left = std::min(left, int(i % now.w));
                    right = std::max(right, int(i % now.w));
                }
            Area depth{};
            if (w.layers)
                depth = Inside(now, scale);
            std::vector<Pixel> out(now.ink.size());
            for (size_t at = 0; at < out.size(); at++)
            {
                const int x = int(at % now.w), y = int(at / now.w);
                const float ink = now.ink[at];
                Colour4 around = now.distance[at] >= kReach ? style.back : style.Around(now.distance[at], now.angle[at]);
                if (w.backdrop || w.tile != 0)
                {
                    const Colour4& b = style.backdrop[w.tile != 0 ? size_t(y / scale) * (now.w / scale) + x / scale : size_t(y / scale)];
                    const float t = std::clamp((now.distance[at] - (w.tile != 0 ? 1.5f : 2.5f)) / (w.tile != 0 ? 3 : 4), 0.f, 1.f);
                    around = { around.r + (b.r - around.r) * t, around.g + (b.g - around.g) * t, around.b + (b.b - around.b) * t,
                               around.a + (b.a - around.a) * t };
                }
                Colour4 in = style.inside;
                if (w.shade)
                {
                    const float t = std::clamp(float(x - left) / std::max(1, right - left), 0.f, 1.f);
                    const Colour4 &r = style.rows[size_t(y / scale)], &c = style.columns[size_t(old.left + t * (old.right - old.left))];
                    auto mix = [](float u, float v, float m) { return m > 1 ? std::clamp(u + v - m, 0.f, 255.f) : u; };
                    in = { mix(r.r, c.r, in.r), mix(r.g, c.g, in.g), mix(r.b, c.b, in.b), in.a };
                }
                if (w.layers && ink > 0)
                {
                    const float d = std::clamp(depth.distance[at] * 2 - 1, 0.f, kDepths - 1.001f);
                    const float row = std::clamp((y + 0.5f) / scale - 0.5f, 0.f, float(style.layers.size()) - 1.001f);
                    const size_t d0 = size_t(d), r0 = size_t(row);
                    const float fd = d - d0, fr = row - r0;
                    in = {};
                    auto add = [&](const Colour4& c, float part) { in.r += c.r * part; in.g += c.g * part; in.b += c.b * part; in.a += c.a * part; };
                    add(style.layers[r0][d0], (1 - fr) * (1 - fd));
                    add(style.layers[r0][d0 + 1], (1 - fr) * fd);
                    add(style.layers[r0 + 1][d0], fr * (1 - fd));
                    add(style.layers[r0 + 1][d0 + 1], fr * fd);
                }
                const float a = in.a * ink + around.a * (1 - ink);
                auto channel = [&](float i, float o) {
                    return uint8_t(std::clamp((i * ink + o * (1 - ink)) / std::max(a, 0.004f) + 0.5f, 0.f, 255.f));
                };
                out[at] = { channel(in.r, around.r), channel(in.g, around.g), channel(in.b, around.b), uint8_t(a * 255 + 0.5f) };
                if (a < 0.004f) // invisible: the colour of the edge, so that nothing shows when the image is made smaller
                {
                    const Colour4 e = style.Around(1, 0);
                    out[at] = { uint8_t(e.r), uint8_t(e.g), uint8_t(e.b), 0 };
                }
            }
            return out;
        }

        // The letters of the battle words are the ones of the titles, but the font has them too small for that size. They are
        // taken from the words of the player's own copy; only the accents and three letters that no word has are drawn.
        const Words kLetters[] = {
            { "spani/game/game.dat", 6, 19, 1024, 1024, 4, 370, 764, 444, u"READY??", 0.15f, Ink::Solid, Align::Left, 378, 433 },
            { "spani/game/game.dat", 6, 19, 1024, 1024, 4, 446, 764, 534, u"BATTLE!", 0.15f, Ink::Solid, Align::Left, 456, 520 },
            { "spani/game/game.dat", 15, 19, 1024, 2048, 4, 1099, 764, 1170, u"GOOD!", 0.17f, Ink::Solid, Align::Left, 1105, 1161 },
            { "spani/game/game.dat", 15, 19, 1024, 2048, 4, 892, 764, 985, u"VICTORY", 0.27f, Ink::Solid, Align::Left, 907, 970 },
            { "spani/game/game.dat", 15, 19, 1024, 2048, 4, 998, 764, 1087, u"GAMEOVER", 0.15f, Ink::Solid, Align::Left, 1006, 1065 },
            { "spani/game/game.dat", 2, 19, 1024, 1024, 4, 153, 596, 241, u"DEFEAT", 0.27f, Ink::Solid, Align::Left, 161, 229 },
            { "spani/game/game.dat", 3, 19, 1024, 1024, 10, 866, 424, 940, u"SPECIALSHOT", 0.13f, Ink::Light, Align::Left, 879, 927, 0, 1, 1.5f, { 0, 0, 0, 175 } },
            { "spani/game/game.dat", 3, 19, 1024, 1024, 2, 4, 766, 86, u"YOURBAKUGANWON!", 0.14f, Ink::Solid, Align::Left, 19, 71 },
        };

        bool LoadBattle(const std::vector<uint8_t>& file, Font& font)
        {
            constexpr int kMargin = 6, kTop = 24, kHeight = 64, kBase = kTop + kHeight;
            font.size = Font::kLargest;
            font.columns = 16;
            font.width = font.size * font.columns;
            font.capTop = kTop;
            font.baseline = kBase;
            font.ink.assign(size_t(font.width) * font.width, 0.f);
            std::array<bool, 256> have{};
            for (const Words& w : kLetters)
            {
                const size_t xtx = FindTexture(file, w.texture, w.textures, w.width, w.height);
                if (!xtx)
                    return false;
                const int aw = w.right - w.left, ah = w.bottom - w.top;
                std::vector<float> ink(size_t(aw) * ah);
                for (size_t i = 0; i < ink.size(); i++)
                    ink[i] = InkOf(w, ReadPixel(file, xtx, uint32_t(w.left + i % aw), uint32_t(w.top + i / aw)));
                // The letters do not touch each other: one number for each.
                std::vector<int> owner(ink.size(), -1);
                struct Part { int left, count; };
                std::vector<Part> parts;
                std::vector<size_t> todo;
                for (size_t i = 0; i < ink.size(); i++)
                {
                    if (owner[i] >= 0 || ink[i] < 0.75f)
                        continue;
                    parts.push_back({ aw, 0 });
                    owner[i] = int(parts.size()) - 1;
                    todo.push_back(i);
                    while (!todo.empty())
                    {
                        const size_t at = todo.back();
                        todo.pop_back();
                        const int x = int(at % aw), y = int(at / aw);
                        parts.back().left = std::min(parts.back().left, x);
                        parts.back().count++;
                        for (const auto& [dx, dy] : { std::pair{ 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } })
                            if (const int nx = x + dx, ny = y + dy; nx >= 0 && ny >= 0 && nx < aw && ny < ah)
                                if (const size_t n = size_t(ny) * aw + nx; owner[n] < 0 && ink[n] >= 0.75f)
                                {
                                    owner[n] = owner[i];
                                    todo.push_back(n);
                                }
                    }
                }
                std::vector<int> order;
                for (int i = 0; i < int(parts.size()); i++)
                    if (parts[size_t(i)].count >= 20)
                        order.push_back(i);
                std::sort(order.begin(), order.end(), [&](int a, int b) { return parts[size_t(a)].left < parts[size_t(b)].left; });
                const std::u16string_view text = w.text;
                if (order.size() != text.size())
                    return false;
                for (size_t i = 0; i < text.size(); i++)
                {
                    const char16_t c = text[i];
                    if (have[c])
                        continue;
                    have[c] = true;
                    const int one = order[i], two = i + 1 < text.size() && c == u'?' && text[i + 1] == c ? order[i + 1] : one;
                    std::vector<float> own(ink.size()); // this letter with its soft edge
                    float left = float(aw);
                    const float base = float(w.baseline - w.top);
                    for (int y = 0; y < ah; y++)
                        for (int x = 0; x < aw; x++)
                        {
                            bool mine = false;
                            for (int dy = -1; dy <= 1; dy++)
                                for (int dx = -1; dx <= 1; dx++)
                                    if (x + dx >= 0 && y + dy >= 0 && x + dx < aw && y + dy < ah)
                                        if (const int o = owner[size_t(y + dy) * aw + x + dx]; o >= 0 && (o == one || o == two))
                                            mine = true;
                            if (!mine)
                                continue;
                            own[size_t(y) * aw + x] = ink[size_t(y) * aw + x];
                            left = std::min(left, x - w.slant * (base - y - 0.5f));
                        }
                    const float k = float(w.baseline - w.capTop) / kHeight; // pixels of the image per pixel of the cell
                    auto at = [&](int x, int y) { return x < 0 || y < 0 || x >= aw || y >= ah ? 0.f : own[size_t(y) * aw + x]; };
                    for (int y = 0; y < font.size; y++)
                        for (int x = 0; x < font.size; x++)
                        {
                            const float up = (kBase - y - 0.5f) * k;
                            const float sx = left + (x + 0.5f - kMargin) * k + w.slant * up - 0.5f, sy = base - up - 0.5f;
                            const int ix = int(std::floor(sx)), iy = int(std::floor(sy));
                            float sum = 0;
                            for (int j = -1; j <= 2; j++)
                                for (int n = -1; n <= 2; n++)
                                    if (const float v = at(ix + n, iy + j); v > 0)
                                        sum += v * Cubic(sx - ix - n) * Cubic(sy - iy - j);
                            *font.Pixel(Font::Cell(c), x, y) = std::clamp(sum, 0.f, 1.f);
                        }
                    if (w.bold > 0) // strokes as thick as in the other words
                    {
                        std::vector<float> thick(size_t(font.size) * font.size);
                        for (int y = 2; y < font.size - 2; y++)
                            for (int x = 2; x < font.size - 2; x++)
                                if (const float v = *font.Pixel(Font::Cell(c), x, y); v > 0)
                                    for (int dy = -2; dy <= 2; dy++)
                                        for (int dx = -2; dx <= 2; dx++)
                                            if (dx * dx + dy * dy <= w.bold * w.bold)
                                            {
                                                float& to = thick[size_t(y + dy) * font.size + x + dx];
                                                to = std::max(to, v);
                                            }
                        for (int y = 0; y < font.size; y++)
                            for (int x = 0; x < font.size; x++)
                                *font.Pixel(Font::Cell(c), x, y) = thick[size_t(y) * font.size + x];
                    }
                }
            }
            // The steps of the image's pixels disappear with a light blur; the edge is made sharp again when writing.
            constexpr float kBlur[4] = { 0.28f, 0.22f, 0.11f, 0.03f };
            for (int pass = 0; pass < 2; pass++)
            {
                const std::vector<float> from = font.ink;
                const size_t step = pass ? size_t(font.width) : 1;
                for (size_t i = step * 3; i + step * 3 < from.size(); i++)
                {
                    float sum = from[i] * kBlur[0];
                    for (size_t k = 1; k < 4; k++)
                        sum += (from[i - k * step] + from[i + k * step]) * kBlur[k];
                    font.ink[i] = sum;
                }
            }
            auto stroke = [&](char16_t c, float x0, float y0, float x1, float y1, float radius, bool cut = false) {
                for (int y = 0; y < font.size; y++)
                    for (int x = 0; x < font.size; x++)
                    {
                        const float px = x + 0.5f - x0, py = y + 0.5f - y0, dx = x1 - x0, dy = y1 - y0;
                        const float t = std::clamp((px * dx + py * dy) / (dx * dx + dy * dy), 0.f, 1.f);
                        float& to = *font.Pixel(Font::Cell(c), x, y);
                        const float v = std::clamp((radius - std::hypot(px - t * dx, py - t * dy)) / 2 + 0.5f, 0.f, 1.f);
                        to = cut ? std::min(to, 1 - v) : std::max(to, v);
                    }
            };
            auto copy = [&](char16_t from, char16_t to, bool mirror) {
                font.FindEdges(from);
                const Font::Glyph g = font.glyphs[from];
                for (int y = 0; y < font.size; y++)
                    for (int x = 0; x < font.size; x++)
                        *font.Pixel(Font::Cell(to), x, y) = font.At(Font::Cell(from), mirror ? g.left + g.right - x : x, y);
                return (g.left + g.right + 1) / 2.f;
            };
            // In the game's words these openings are only a line of light between two strokes.
            stroke(u'E', kMargin + 15, kTop + 17.5f, kMargin + 80, kTop + 17.5f, 1.6f, true);
            stroke(u'F', kMargin + 15, kTop + 17.5f, kMargin + 80, kTop + 17.5f, 1.6f, true);
            stroke(u'G', kMargin + 18, kTop + 21, kMargin + 90, kTop + 21, 1.6f, true);
            stroke(u'G', kMargin + 18, kTop + 21, kMargin + 18, kTop + 36, 1.6f, true);
            for (const auto& [plain, accented] : { std::pair{ u'A', u'Á' }, { u'E', u'É' }, { u'I', u'Í' }, { u'O', u'Ó' }, { u'U', u'Ú' } })
            {
                const float x = copy(plain, accented, false);
                stroke(accented, x - 4, kTop - 9, x + 9, kTop - 16, 6);
            }
            const float x = copy(u'C', u'Ç', false);
            stroke(u'Ç', x, kBase, x + 1, kBase + 6, 3.5f);
            stroke(u'Ç', x + 1, kBase + 6, x + 4, kBase + 11, 3.5f);
            stroke(u'Ç', x + 4, kBase + 11, x - 7, kBase + 14, 3.5f);
            copy(u'L', u'J', true);
            stroke(u'X', kMargin + 8, kTop + 8, kMargin + 52, kBase - 8, 8);
            stroke(u'X', kMargin + 52, kTop + 8, kMargin + 8, kBase - 8, 8);
            for (int c = '!'; c < 256; c++)
                font.FindEdges(c);
            font.FindFlat();
            return true;
        }

        // The new word at the two sizes. Only reads the file: many are made at the same time.
        struct Made
        {
            gpu::sharp::Rect sharp;
            std::vector<Pixel> plain;
        };
        bool Make(const std::vector<uint8_t>& file, size_t xtx, const Words& w, const Font& font, Made& made)
        {
            Area old{ w.right - w.left, w.bottom - w.top };
            std::vector<Pixel> px(size_t(old.w) * old.h);
            old.ink.resize(px.size());
            Box box;
            for (int y = 0; y < old.h; y++)
                for (int x = 0; x < old.w; x++)
                {
                    const size_t at = size_t(y) * old.w + x;
                    px[at] = ReadPixel(file, xtx, uint32_t(w.left + x), uint32_t(w.top + y));
                    old.ink[at] = InkOf(w, px[at]);
                    if (old.ink[at] > 0.5f)
                    {
                        box.left = std::min(box.left, x);
                        box.right = std::max(box.right, x);
                        box.top = std::min(box.top, y);
                        box.bottom = std::max(box.bottom, y);
                    }
                }
            if (box.right < box.left)
                return false;
            Measure(old, 1);
            const Style style = Learn(w, old, px);
            const int capTop = w.capTop ? w.capTop - w.top : box.top, baseline = w.baseline ? w.baseline - w.top : box.bottom + 1;

            // The version of the renderer, larger.
            const auto large = Draw(w, font, style, box, capTop, baseline, int(gpu::sharp::kScale));
            made.sharp = { uint32_t(w.left), uint32_t(w.top), uint32_t(old.w), uint32_t(old.h), std::vector<uint8_t>(large.size() * 4) };
            for (size_t i = 0; i < large.size(); i++)
            {
                const uint8_t c[4] = { large[i].r, large[i].g, large[i].b, large[i].a };
                memcpy(&made.sharp.rgba[i * 4], c, 4);
            }

            // The one of the game's own size: the same, made smaller.
            constexpr int kScale = int(gpu::sharp::kScale);
            made.plain.resize(px.size());
            for (int y = 0; y < old.h; y++)
                for (int x = 0; x < old.w; x++)
                {
                    float sum[4]{}, flat[3]{};
                    for (int i = 0; i < kScale * kScale; i++)
                    {
                        const Pixel& p = large[size_t(y * kScale + i / kScale) * old.w * kScale + x * kScale + i % kScale];
                        const float c[3] = { float(p.r), float(p.g), float(p.b) };
                        for (int k = 0; k < 3; k++)
                        {
                            sum[k] += c[k] * p.a;
                            flat[k] += c[k] / (kScale * kScale);
                        }
                        sum[3] += p.a;
                    }
                    auto channel = [&](int k) { return uint8_t((sum[3] > 0 ? sum[k] / sum[3] : flat[k]) + 0.5f); };
                    made.plain[size_t(y) * old.w + x] = { channel(0), channel(1), channel(2), uint8_t(sum[3] / (kScale * kScale) + 0.5f) };
                }
            return true;
        }

        // Into the game's image. Whole blocks around the area; what is outside the area stays as it was.
        bool Put(std::vector<uint8_t>& file, size_t xtx, const Words& w, const std::vector<Pixel>& fresh)
        {
            const int areaW = w.right - w.left;
            const int left = w.left & ~3, top = w.top & ~3, right = std::min((w.right + 3) & ~3, int(w.width)),
                      bottom = std::min((w.bottom + 3) & ~3, int(w.height));
            std::vector<Pixel> out(size_t(right - left) * (bottom - top));
            for (int y = top; y < bottom; y++)
                for (int x = left; x < right; x++)
                {
                    const int ax = x - w.left, ay = y - w.top;
                    const bool inside = ax >= 0 && ay >= 0 && ax < areaW && ay < w.bottom - w.top;
                    out[size_t(y - top) * (right - left) + x - left] = inside ? fresh[size_t(ay) * areaW + ax]
                                                                              : ReadPixel(file, xtx, uint32_t(x), uint32_t(y));
                }
            return WriteBlocks(file, xtx, uint32_t(left), uint32_t(top), uint32_t(right - left), uint32_t(bottom - top), out);
        }
    }

    bool MakeLetters(const std::vector<uint8_t>& file, Letters& out)
    {
        constexpr int kScale = 3, kShadow = 7, m = Letters::kMargin;
        Font font;
        if (!LoadFont(file, Face::Text, font))
            return false;
        // Rows that any letter uses, accents included.
        int top = font.size, bottom = 0;
        for (int c = '!'; c < 256; c++)
            for (int y = 0; y < font.size; y++)
                for (int x = 0; x < font.size; x++)
                    if (font.At(Font::Cell(c), x, y) > 0.2f)
                        top = std::min(top, y), bottom = std::max(bottom, y + 1);
        out.width = 2048;
        out.boxHeight = (bottom - top) * kScale + 2 * m;
        out.capTop = (font.capTop - top) * kScale + m;
        out.baseline = (font.baseline - top) * kScale + m;
        out.space = int(8.f * (font.baseline - font.capTop) / 17.f * kScale);
        int px = 0, py = 0;
        for (int c = '!'; c < 256; c++)
        {
            const Font::Glyph g = font.glyphs[c];
            if (g.right < g.left)
                continue;
            const int w = (g.right - g.left + 1) * kScale, step = 2 * (w + 2 * m);
            if (px + step > out.width)
                px = 0, py += out.boxHeight;
            out.glyphs[size_t(c)] = { px, py, w };
            px += step;
        }
        out.height = py + out.boxHeight;
        out.alpha.assign(size_t(out.width) * out.height, 0);
        for (int c = '!'; c < 256; c++)
        {
            const Letters::Glyph& g = out.glyphs[size_t(c)];
            const int w = g.width + 2 * m, h = out.boxHeight;
            if (!g.width)
                continue;
            std::vector<float> ink(size_t(w) * h), shadow(ink.size());
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                {
                    const float v = font.Sample(Font::Cell(c), (x - m + 0.5f) / kScale - 0.5f + font.glyphs[c].left, (y - m + 0.5f) / kScale - 0.5f + top);
                    ink[size_t(y) * w + x] = std::clamp((v - 0.5f) * kScale * 0.9f + 0.5f, 0.f, 1.f);
                }
            // Shadow: the letter made wider, fading out.
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                {
                    float most = 0;
                    for (int dy = -kShadow; dy <= kShadow; dy++)
                        for (int dx = -kShadow; dx <= kShadow; dx++)
                        {
                            const int sx = x + dx, sy = y + dy;
                            if (sx < 0 || sy < 0 || sx >= w || sy >= h || ink[size_t(sy) * w + sx] <= most)
                                continue;
                            const float away = std::sqrt(float(dx * dx + dy * dy)) / kShadow;
                            most = std::max(most, ink[size_t(sy) * w + sx] * std::clamp((1 - away) * 2.2f, 0.f, 1.f));
                        }
                    shadow[size_t(y) * w + x] = most;
                }
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                {
                    uint8_t* to = &out.alpha[size_t(g.y + y) * out.width + g.x + x];
                    to[0] = uint8_t(ink[size_t(y) * w + x] * 255 + 0.5f);
                    to[w] = uint8_t(shadow[size_t(y) * w + x] * 255 + 0.5f);
                }
        }
        out.gaps.assign(256 * 256, 0);
        for (int a = '!'; a < 256; a++)
            for (int b = '!'; b < 256; b++)
                if (out.glyphs[size_t(a)].width && out.glyphs[size_t(b)].width)
                    out.gaps[size_t(a) * 256 + b] = int8_t(std::lround(Gap(font, char16_t(a), char16_t(b)) * kScale));
        return true;
    }

    std::vector<uint8_t> BalloonPattern(const std::vector<uint8_t>& window, int& w, int& h)
    {
        const size_t xtx = FindTexture(window, 0, 1, 1024, 256);
        if (!xtx)
            return {};
        constexpr int kLeft = 274, kTop = 5;
        w = 410, h = 149;
        std::vector<uint8_t> out(size_t(w) * h);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                out[size_t(y) * w + x] = ReadPixel(window, xtx, uint32_t(kLeft + x), uint32_t(kTop + y)).a;
        return out;
    }

    bool HasWords(std::string_view name)
    {
        return std::any_of(std::begin(kWords), std::end(kWords), [&](const Words& w) { return name == w.file; });
    }

    bool PatchWords(std::string_view name, std::vector<uint8_t>& file, const std::vector<uint8_t>& fontFile)
    {
        Font fonts[3];
        if (!LoadFont(fontFile, Face::Text, fonts[0]) || !LoadFont(fontFile, Face::Title, fonts[1]))
            return false;
        struct Job { const Words* w; size_t xtx; Made made; bool ok; };
        std::vector<Job> jobs;
        bool battle = false;
        for (const Words& w : kWords)
        {
            if (name != w.file)
                continue;
            const size_t xtx = FindTexture(file, w.texture, w.textures, w.width, w.height);
            if (!xtx)
                return false;
            battle |= w.face == Face::Battle;
            jobs.push_back({ &w, xtx, {}, false });
        }
        if (battle && !LoadBattle(file, fonts[2]))
            return false;
        std::atomic<size_t> next{ 0 };
        auto work = [&] {
            for (size_t i; (i = next++) < jobs.size();)
                jobs[i].ok = Make(file, jobs[i].xtx, *jobs[i].w, fonts[size_t(jobs[i].w->face)], jobs[i].made);
        };
        {
            std::vector<std::jthread> threads;
            for (size_t i = 1; i < std::min<size_t>({ jobs.size(), std::thread::hardware_concurrency(), 8 }); i++)
                threads.emplace_back(work);
            work();
        }
        const std::vector<uint8_t> before = file;
        struct Done { uint32_t w, h; std::vector<gpu::sharp::Rect> words; };
        std::map<size_t, Done> done; // by place of the image in the file
        for (Job& job : jobs)
        {
            if (!job.ok || !Put(file, job.xtx, *job.w, job.made.plain))
                return false;
            Done& d = done[job.xtx];
            d.w = job.w->width;
            d.h = job.w->height;
            d.words.push_back(std::move(job.made.sharp));
        }
        for (auto& [xtx, d] : done)
        {
            DropSmallerCopies(file, xtx);
            size_t size = 0;
            const auto blocks = PlainBlocks(before, xtx, d.w, d.h, size);
            if (!blocks.empty())
                gpu::sharp::Register(&file[xtx + 68], size, blocks, d.w, d.h, std::move(d.words));
        }
        return true;
    }
}
