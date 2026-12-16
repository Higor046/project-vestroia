// Project Vestroia - achievements: XDBF reader, progress file, icon atlas (see achievements.h).
#include "achievements.h"
#include "vestroia.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

namespace vestroia::achievements
{
    namespace
    {
        using Microsoft::WRL::ComPtr;

        // Big-endian reads; out of range reads give 0 and set `bad`.
        struct Reader
        {
            const uint8_t* p = nullptr;
            size_t size = 0;
            bool bad = false;
            uint32_t Get(size_t at, int bytes)
            {
                if (at > size || size - at < size_t(bytes))
                {
                    bad = true;
                    return 0;
                }
                uint32_t v = 0;
                for (int i = 0; i < bytes; i++)
                    v = v << 8 | p[at + i];
                return v;
            }
            uint32_t U16(size_t at) { return Get(at, 2); }
            uint32_t U32(size_t at) { return Get(at, 4); }
            Reader Sub(size_t at, size_t length) const
            {
                Reader r;
                if (at <= size && length <= size - at)
                    r.p = p + at, r.size = length;
                else
                    r.bad = true;
                return r;
            }
        };

        // Some of the game's texts end with a line break or have one in the middle.
        std::string Clean(const uint8_t* p, size_t n)
        {
            std::string s;
            for (size_t i = 0; i < n && p[i]; i++)
            {
                char c = char(p[i]);
                if (c == '\r' || c == '\n' || c == '\t')
                    c = ' ';
                if (c == ' ' && (s.empty() || s.back() == ' '))
                    continue;
                s += c;
            }
            while (!s.empty() && s.back() == ' ')
                s.pop_back();
            return s;
        }

        struct Portuguese { uint32_t id; const char *name, *howTo, *unlocked; };
        const Portuguese kPortugueseTexts[] = {
#include "achievements_pt.inc"
        };

        constexpr uint32_t kXdbf = 0x58444246, kXach = 0x58414348, kXstr = 0x58535452;
        constexpr uint32_t kMetadata = 1, kImage = 2, kStrings = 3;

        bool ReadFile(const fs::path& path, std::vector<uint8_t>& out)
        {
            FILE* f = _wfopen(path.c_str(), L"rb");
            if (!f)
                return false;
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, 0, SEEK_SET);
            bool ok = size > 0 && size < 64 << 20;
            if (ok)
            {
                out.resize(size_t(size));
                ok = fread(out.data(), 1, out.size(), f) == out.size();
            }
            fclose(f);
            return ok;
        }

        bool WriteFileSafely(const fs::path& path, const void* data, size_t size)
        {
            std::error_code ec;
            fs::create_directories(path.parent_path(), ec);
            fs::path temp = path;
            temp += L".tmp";
            FILE* f = _wfopen(temp.c_str(), L"wb");
            if (!f)
                return false;
            bool ok = !size || fwrite(data, 1, size, f) == size;
            ok = fclose(f) == 0 && ok;
            return ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        }

        fs::path Folder(const fs::path& userdata) { return userdata / "achievements"; }
    }

    const Item* Catalog::Find(uint32_t id) const
    {
        for (const Item& item : items)
            if (item.id == id)
                return &item;
        return nullptr;
    }

    bool Parse(const uint8_t* data, size_t size, Catalog& out)
    {
        out = {};
        Reader r;
        r.p = data;
        r.size = size;
        // Header: magic, version, entry table length and count, free table length and count.
        if (r.U32(0) != kXdbf)
            return false;
        uint32_t tableLength = r.U32(8), count = r.U32(12), freeLength = r.U32(16);
        if (r.bad || count > tableLength || tableLength > 65536 || freeLength > 65536)
            return false;
        size_t base = 24 + size_t(tableLength) * 18 + size_t(freeLength) * 8;
        auto find = [&](uint32_t space, uint32_t id) {
            for (uint32_t i = 0; i < count; i++)
            {
                size_t e = 24 + size_t(i) * 18; // namespace u16, id u64, offset u32, length u32
                if (r.U16(e) == space && r.U32(e + 2) == 0 && r.U32(e + 6) == id)
                    return r.Sub(base + r.U32(e + 10), r.U32(e + 14));
            }
            Reader none;
            none.bad = true;
            return none;
        };
        auto strings = [&](uint32_t language) {
            std::map<uint32_t, std::string> table;
            Reader s = find(kStrings, language);
            if (s.bad || s.U32(0) != kXstr)
                return table;
            size_t at = 14;
            for (uint32_t i = 0, n = s.U16(12); i < n; i++)
            {
                uint32_t id = s.U16(at), length = s.U16(at + 2);
                Reader text = s.Sub(at + 4, length);
                if (s.bad || text.bad)
                    break;
                table[id] = Clean(text.p, text.size);
                at += 4 + length;
            }
            return table;
        };
        const struct { Language ours; uint32_t theirs; } kTables[] = { { kEnglish, 1 }, { kGerman, 3 }, { kFrench, 4 }, { kSpanish, 5 }, { kItalian, 6 } };
        std::map<uint32_t, std::string> tables[kLanguages];
        for (auto& t : kTables)
            tables[t.ours] = strings(t.theirs);

        Reader a = find(kMetadata, kXach);
        if (a.bad || a.U32(0) != kXach)
            return false;
        constexpr uint32_t kMaxItems = 512; // a damaged count must not cost gigabytes of icons
        for (uint32_t i = 0, n = std::min(a.U16(12), kMaxItems); i < n; i++)
        {
            size_t e = 14 + size_t(i) * 36; // id, name, unlocked text, how-to (u16), image u32, points u16, ...
            Item item;
            item.id = a.U16(e);
            uint32_t name = a.U16(e + 2), unlocked = a.U16(e + 4), howTo = a.U16(e + 6), image = a.U32(e + 8);
            item.points = int(a.U16(e + 12));
            if (a.bad)
                break;
            for (auto& t : kTables)
            {
                auto text = [&](uint32_t id) {
                    auto it = tables[t.ours].find(id);
                    return it == tables[t.ours].end() ? std::string() : it->second;
                };
                item.text[t.ours] = { text(name), text(howTo), text(unlocked) };
            }
            for (const Portuguese& p : kPortugueseTexts)
                if (p.id == item.id)
                    item.text[kPortuguese] = { p.name, p.howTo, p.unlocked };
            Reader png = find(kImage, image);
            if (!png.bad)
                item.png.assign(png.p, png.p + png.size);
            out.points += item.points;
            out.items.push_back(std::move(item));
        }
        return !out.items.empty();
    }

    bool LoadCatalog(const fs::path& userdata, Catalog& out)
    {
        std::vector<uint8_t> data;
        return ReadFile(Folder(userdata) / "game.xdbf", data) && Parse(data.data(), data.size(), out);
    }

    bool SaveCatalog(const fs::path& userdata, const uint8_t* data, size_t size)
    {
        fs::path path = Folder(userdata) / "game.xdbf";
        std::vector<uint8_t> old;
        if (ReadFile(path, old) && old.size() == size && !memcmp(old.data(), data, size))
            return true;
        return WriteFileSafely(path, data, size);
    }

    fs::path UnlockedPath(const fs::path& userdata) { return Folder(userdata) / "unlocked.tsv"; }

    Unlocked LoadUnlocked(const fs::path& userdata)
    {
        Unlocked result;
        std::vector<uint8_t> data;
        if (!ReadFile(UnlockedPath(userdata), data))
            return result;
        data.push_back(0);
        for (char* line = reinterpret_cast<char*>(data.data()); *line;)
        {
            char* end = nullptr;
            unsigned long id = strtoul(line, &end, 10);
            if (end != line && id && id < 65536)
                result[uint32_t(id)] = *end == '\t' ? strtoll(end + 1, nullptr, 10) : 0;
            line += strcspn(line, "\n");
            if (*line)
                line++;
        }
        return result;
    }

    bool SaveUnlocked(const fs::path& userdata, const Unlocked& unlocked)
    {
        std::string text;
        for (auto& [id, time] : unlocked)
            text += std::to_string(id) + "\t" + std::to_string(time) + "\n";
        return WriteFileSafely(UnlockedPath(userdata), text.data(), text.size());
    }

    Language ResolveLanguage(int setting)
    {
        if (setting >= 1 && setting <= kLanguages)
            return Language(setting - 1);
        return vestroia::Portuguese() ? kPortuguese : kEnglish;
    }

    const char* LanguageName(int setting)
    {
        const char* names[] = { T("Automático", "Automatic"), "Português (Brasil)", "English", "Deutsch", "Français", "Español", "Italiano" };
        return names[std::clamp(setting, 0, int(kLanguages))];
    }

    const Text& TextOf(const Item& item, Language language)
    {
        const Text& t = item.text[language];
        return t.name.empty() ? item.text[kEnglish] : t;
    }

    const char* UnlockedTitle(Language language)
    {
        static const char* kTitles[kLanguages] = { "Conquista desbloqueada", "Achievement unlocked", "Erfolg freigeschaltet", "Succès déverrouillé", "Logro desbloqueado",
                                                   "Obiettivo sbloccato" };
        return kTitles[language];
    }

    // ---- atlas ----
    namespace
    {
        bool DecodePng(IWICImagingFactory* wic, const std::vector<uint8_t>& png, std::vector<uint8_t>& rgba)
        {
            ComPtr<IWICStream> stream;
            ComPtr<IWICBitmapDecoder> decoder;
            ComPtr<IWICBitmapFrameDecode> frame;
            ComPtr<IWICFormatConverter> converter;
            UINT w = 0, h = 0;
            if (png.empty() || FAILED(wic->CreateStream(&stream)) ||
                FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(png.data()), DWORD(png.size()))) ||
                FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || FAILED(decoder->GetFrame(0, &frame)) ||
                FAILED(wic->CreateFormatConverter(&converter)) ||
                FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
                FAILED(converter->GetSize(&w, &h)) || w != UINT(kIcon) || h != UINT(kIcon))
                return false;
            rgba.resize(size_t(kIcon) * kIcon * 4);
            return SUCCEEDED(converter->CopyPixels(nullptr, kIcon * 4, UINT(rgba.size()), rgba.data()));
        }

        // ---- the sphere of the toast: our own drawing, in a 88x88 space ----
        struct P { float x, y; };
        using Line = std::vector<P>;

        Line Curve(P a, P b, P c) // quadratic
        {
            Line l;
            for (int i = 0; i <= 10; i++)
            {
                float t = i / 10.0f, u = 1 - t;
                l.push_back({ u * u * a.x + 2 * u * t * b.x + t * t * c.x, u * u * a.y + 2 * u * t * b.y + t * t * c.y });
            }
            return l;
        }

        float Distance(const Line& l, float x, float y)
        {
            float best = 1e9f;
            for (size_t i = 0; i + 1 < l.size(); i++)
            {
                float dx = l[i + 1].x - l[i].x, dy = l[i + 1].y - l[i].y;
                float t = std::clamp(((x - l[i].x) * dx + (y - l[i].y) * dy) / std::max(dx * dx + dy * dy, 1e-6f), 0.0f, 1.0f);
                float ex = l[i].x + t * dx - x, ey = l[i].y + t * dy - y;
                best = std::min(best, ex * ex + ey * ey);
            }
            return std::sqrt(best);
        }

        bool Inside(const Line& l, float x, float y)
        {
            bool in = false;
            for (size_t i = 0, j = l.size() - 1; i < l.size(); j = i++)
                if ((l[i].y > y) != (l[j].y > y) && x < (l[j].x - l[i].x) * (y - l[i].y) / (l[j].y - l[i].y) + l[i].x)
                    in = !in;
            return in;
        }

        void DrawSphere(Atlas& atlas)
        {
            auto mirrored = [](Line l) {
                for (P& p : l)
                    p.x = 88 - p.x;
                return l;
            };
            auto joined = [](Line a, const Line& b) {
                a.insert(a.end(), b.begin(), b.end());
                return a;
            };
            Line side = joined(Curve({ 0, 34 }, { 24, 40 }, { 30, 58 }), Curve({ 30, 58 }, { 32, 74 }, { 26, 88 }));
            Line panel = joined(side, { { 0, 88 } });
            Line top = joined(Curve({ 22, 6 }, { 30, 24 }, { 44, 28 }), Curve({ 44, 28 }, { 58, 24 }, { 66, 6 }));
            Line bottom = joined(Curve({ 30, 58 }, { 37, 64 }, { 44, 64 }), Curve({ 44, 64 }, { 51, 64 }, { 58, 58 }));
            Line core = { { 44, 31 }, { 55, 40 }, { 51, 54 }, { 37, 54 }, { 33, 40 }, { 44, 31 } };
            Line gold = Curve({ 8, 48 }, { 18, 51 }, { 21, 62 });
            const Line dark[] = { side, mirrored(side), top, bottom, core, { { 44, 0 }, { 44, 88 } } };
            const Line panels[] = { panel, mirrored(panel) }, golds[] = { gold, mirrored(gold) };
            constexpr int kSamples = 2;
            for (int py = 0; py < kSphere; py++)
                for (int px = 0; px < kSphere; px++)
                {
                    float sum[4] = {};
                    for (int s = 0; s < kSamples * kSamples; s++)
                    {
                        float x = (px + (s % kSamples + 0.5f) / kSamples) * 88 / kSphere, y = (py + (s / kSamples + 0.5f) / kSamples) * 88 / kSphere;
                        if ((x - 44) * (x - 44) + (y - 44) * (y - 44) > 44 * 44)
                            continue;
                        // Red ball lit from the top left.
                        float d = std::min(std::sqrt((x - 32) * (x - 32) + (y - 23) * (y - 23)) / 75, 1.0f);
                        const float a[3] = { 255, 115, 99 }, b[3] = { 215, 25, 32 }, c[3] = { 94, 6, 13 };
                        float color[3];
                        for (int i = 0; i < 3; i++)
                            color[i] = d < 0.42f ? a[i] + (b[i] - a[i]) * d / 0.42f : b[i] + (c[i] - b[i]) * (d - 0.42f) / 0.58f;
                        auto set = [&](float red, float green, float blue) { color[0] = red, color[1] = green, color[2] = blue; };
                        for (const Line& l : panels)
                            if (Inside(l, x, y))
                                set(125, 10, 18);
                        if (Inside(core, x, y))
                            set(242, 182, 50);
                        for (const Line& l : golds)
                            if (Distance(l, x, y) < 2.0f)
                                set(242, 182, 50);
                        for (const Line& l : dark)
                            if (Distance(l, x, y) < 1.3f)
                                set(38, 7, 10);
                        for (int i = 0; i < 3; i++)
                            sum[i] += color[i];
                        sum[3] += 1;
                    }
                    uint8_t* out = &atlas.rgba[(size_t(atlas.sphereY + py) * atlas.width + px) * 4];
                    for (int i = 0; i < 3; i++)
                        out[i] = sum[3] > 0 ? uint8_t(sum[i] / sum[3] + 0.5f) : 94;
                    out[3] = uint8_t(255 * sum[3] / (kSamples * kSamples) + 0.5f);
                }
        }
    }

    Atlas BuildAtlas(const Catalog& catalog)
    {
        Atlas atlas;
        int count = int(catalog.items.size());
        atlas.width = kColumns * kIcon;
        atlas.rows = (count + kColumns - 1) / kColumns;
        atlas.sphereY = atlas.rows * 2 * kIcon;
        atlas.height = atlas.sphereY + kSphere;
        atlas.rgba.resize(size_t(atlas.width) * atlas.height * 4);
        HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED); // S_FALSE or RPC_E_CHANGED_MODE: already on
        {
            ComPtr<IWICImagingFactory> wic;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
                for (int i = 0; i < count; i++)
                {
                    std::vector<uint8_t> icon;
                    if (!DecodePng(wic.Get(), catalog.items[i].png, icon))
                        continue;
                    for (int y = 0; y < kIcon; y++)
                        for (int x = 0; x < kIcon; x++)
                        {
                            const uint8_t* in = &icon[(size_t(y) * kIcon + x) * 4];
                            size_t at = (size_t((i / kColumns) * kIcon + y) * atlas.width + (i % kColumns) * kIcon + x) * 4;
                            memcpy(&atlas.rgba[at], in, 4);
                            uint8_t* grey = &atlas.rgba[at + size_t(atlas.rows) * kIcon * atlas.width * 4];
                            grey[0] = grey[1] = grey[2] = uint8_t((in[0] * 54 + in[1] * 183 + in[2] * 19) >> 8);
                            grey[3] = in[3];
                        }
                }
        }
        if (SUCCEEDED(com))
            CoUninitialize();
        DrawSphere(atlas);
        return atlas;
    }
}
