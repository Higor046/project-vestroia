// Project Vestroia - subtitles (see subtitle_overlay.h).
//
// Texts: subtitles\<language>.txt next to the game's folder, one line per subtitle, in UTF-8:
//   file <tab> start <tab> end <tab> who speaks <tab> text        (seconds; '#' starts a comment)
// "{NAME}" is the name the player gave to the character; with nobody in "who speaks", no name is shown.
// No file for the language: no subtitles. Letters and balloon drawing come from the player's own copy of the game.
#include "subtitle_overlay.h"
#include "../common.h"
#include "../hooks/subtitles.h"
#include "../kernel/translation.h"
#include "vestroia.h"

#include <imgui.h>
#include <imgui_internal.h> // RegisterUserTexture

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace rt
{
    extern std::filesystem::path g_gameRoot;
    int GameLanguage(); // hooks/game_language.cpp
}

namespace rt::gpu::subtitle
{
    namespace fs = std::filesystem;
    namespace
    {
        struct Line { double start = 0, end = 0; std::string who, text; }; // Latin-1, as the game's font
        using Lines = std::map<std::string, std::vector<Line>>;            // per file

        std::atomic<int> s_size{ 2 };
        std::atomic<bool> s_ready{ false };
        std::map<int, Lines> s_texts; // per game language; not changed after s_ready
        translation::Letters s_letters;
        std::vector<uint8_t> s_pattern;
        int s_patternW = 0, s_patternH = 0;
        std::unique_ptr<ImTextureData> s_lettersTexture, s_patternTexture, s_shadeTexture;

        // On screen (presenter only).
        const Line* s_line = nullptr;
        float s_shown = 0; // 0..1
        uint64_t s_last = 0;

        std::string Latin(std::string_view utf8)
        {
            std::string out;
            for (size_t i = 0; i < utf8.size();)
            {
                const uint8_t c = uint8_t(utf8[i]);
                const int more = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
                uint32_t code = more ? c & (0x3F >> more) : c;
                for (int k = 1; k <= more && i + k < utf8.size(); k++)
                    code = code << 6 | (uint8_t(utf8[i + k]) & 0x3F);
                i += size_t(more) + 1;
                switch (code)
                {
                case 0x2018: case 0x2019: out += '\''; break;
                case 0x201C: case 0x201D: case 0x201E: out += '"'; break;
                case 0x2013: case 0x2014: out += '-'; break;
                case 0x2026: out += "..."; break;
                case 0x0152: out += "OE"; break;
                case 0x0153: out += "oe"; break;
                default: out += code < 256 ? char(code) : '?';
                }
            }
            return out;
        }

        Lines Read(const fs::path& path)
        {
            Lines lines;
            std::ifstream in(path, std::ios::binary);
            std::string row;
            while (std::getline(in, row))
            {
                if (row.starts_with("\xEF\xBB\xBF"))
                    row.erase(0, 3);
                if (!row.empty() && row.back() == '\r')
                    row.pop_back();
                if (row.empty() || row[0] == '#')
                    continue;
                std::array<std::string, 5> part;
                std::istringstream from(row);
                int n = 0;
                while (n < 5 && std::getline(from, part[size_t(n)], '\t'))
                    n++;
                Line line{ atof(part[1].c_str()), atof(part[2].c_str()), Latin(part[3]), Latin(part[4]) };
                if (n == 5 && line.end > line.start && !line.text.empty())
                    lines[part[0]].push_back(std::move(line));
            }
            for (auto& [file, list] : lines)
            {
                std::stable_sort(list.begin(), list.end(), [](const Line& a, const Line& b) { return a.start < b.start; });
                for (size_t i = 0; i < list.size(); i++) // long enough to be read, but never over the next one
                {
                    Line& l = list[i];
                    l.end = std::max(l.end + 0.35, l.start + 0.7 + double(l.text.size()) * 0.045);
                    if (i + 1 < list.size() && l.end > list[i + 1].start - 0.15)
                        l.end = list[i + 1].start; // no gap: the balloon stays
                }
            }
            return lines;
        }

        std::unique_ptr<ImTextureData> Texture(const std::vector<uint8_t>& alpha, int w, int h)
        {
            auto t = std::make_unique<ImTextureData>();
            t->Create(ImTextureFormat_RGBA32, w, h);
            for (size_t i = 0; i < alpha.size(); i++)
                reinterpret_cast<uint32_t*>(t->Pixels)[i] = 0x00FFFFFFu | uint32_t(alpha[i]) << 24;
            t->SetStatus(ImTextureStatus_WantCreate);
            ImGui::RegisterUserTexture(t.get());
            return t;
        }

        const Line* Find()
        {
            if (!s_ready || !s_size)
                return nullptr;
            const voices::Voice voice = voices::Playing();
            if (voice.file.empty())
                return nullptr;
            const auto texts = s_texts.find(GameLanguage());
            if (texts == s_texts.end())
                return nullptr;
            // The movies have the language in the name: "intro_4_3_eng".
            const auto list = texts->second.find(voice.file.starts_with("intro_") ? "intro" : voice.file);
            if (list == texts->second.end())
                return nullptr;
            for (const Line& l : list->second)
                if (voice.seconds >= l.start && voice.seconds < l.end)
                    return &l;
            return nullptr;
        }

        std::string WithName(std::string text)
        {
            if (const size_t at = text.find("{NAME}"); at != std::string::npos)
                text.replace(at, 6, voices::PlayerName());
            return text;
        }

        // Width in pixels of the letters' image.
        float Width(std::string_view text)
        {
            float w = 0;
            for (size_t i = 0; i < text.size(); i++)
            {
                const uint8_t c = uint8_t(text[i]);
                const int letter = s_letters.glyphs[c].width;
                w += letter ? letter : s_letters.space;
                if (i + 1 < text.size() && letter)
                    w += s_letters.gaps[size_t(c) * 256 + uint8_t(text[i + 1])];
            }
            return w;
        }

        std::vector<std::string> Rows(const std::string& text, float most)
        {
            std::vector<std::string> rows(1);
            std::istringstream words(text);
            std::string word;
            while (words >> word)
            {
                std::string longer = rows.back().empty() ? word : rows.back() + " " + word;
                if (!rows.back().empty() && Width(longer) > most)
                    rows.push_back(word);
                else
                    rows.back() = std::move(longer);
            }
            return rows;
        }

        // Rows of about the same length: no word alone in the last one.
        std::vector<std::string> Wrap(const std::string& text, float most)
        {
            std::vector<std::string> rows = Rows(text, most);
            for (float narrow = most * 0.95f; rows.size() > 1 && narrow > most * 0.5f; narrow -= most * 0.05f)
            {
                if (Width(rows.back()) >= most * 0.4f)
                    break;
                std::vector<std::string> other = Rows(text, narrow);
                if (other.size() != rows.size())
                    break;
                rows = std::move(other);
            }
            return rows;
        }

        // `y`: top of the capital letters.
        void Write(ImDrawList* dl, std::string_view text, float x, float y, float scale, ImU32 color, ImU32 shadow)
        {
            constexpr int m = translation::Letters::kMargin;
            const float iw = float(s_letters.width), ih = float(s_letters.height);
            const ImTextureRef image = s_lettersTexture->GetTexRef();
            for (int pass = 0; pass < 2; pass++) // all the shadows under all the letters
            {
                float at = x;
                for (size_t i = 0; i < text.size(); i++)
                {
                    const uint8_t c = uint8_t(text[i]);
                    const auto& g = s_letters.glyphs[c];
                    if (g.width)
                    {
                        const int w = g.width + 2 * m;
                        const float u = float(g.x + (pass ? 0 : w)), top = y - s_letters.capTop * scale;
                        dl->AddImage(image, ImVec2(at - m * scale, top), ImVec2(at + (w - m) * scale, top + s_letters.boxHeight * scale),
                                     ImVec2(u / iw, g.y / ih), ImVec2((u + w) / iw, (g.y + s_letters.boxHeight) / ih), pass ? color : shadow);
                    }
                    at += (g.width ? g.width : s_letters.space) * scale;
                    if (i + 1 < text.size() && g.width)
                        at += s_letters.gaps[size_t(c) * 256 + uint8_t(text[i + 1])] * scale;
                }
            }
        }

        ImU32 Color(float r, float g, float b, float a) { return IM_COL32(int(r), int(g), int(b), int(std::clamp(a, 0.f, 1.f) * 255 + 0.5f)); }

        // The colors of the balloon, from top to bottom.
        std::unique_ptr<ImTextureData> Shade()
        {
            struct Stop { float at, r, g, b, a; };
            static constexpr Stop kStops[] = { { 0, 52, 172, 222, 0.62f }, { 0.42f, 30, 84, 128, 0.68f }, { 1, 8, 16, 34, 0.78f } };
            constexpr int kRows = 128;
            auto t = std::make_unique<ImTextureData>();
            t->Create(ImTextureFormat_RGBA32, 4, kRows);
            t->UseColors = true;
            for (int y = 0; y < kRows; y++)
            {
                const float at = float(y) / (kRows - 1);
                const Stop& s0 = at < kStops[1].at ? kStops[0] : kStops[1];
                const Stop& s1 = at < kStops[1].at ? kStops[1] : kStops[2];
                const float f = (at - s0.at) / (s1.at - s0.at);
                auto mix = [&](float p, float q) { return p + (q - p) * f; };
                std::fill_n(reinterpret_cast<uint32_t*>(t->Pixels) + y * 4, 4, Color(mix(s0.r, s1.r), mix(s0.g, s1.g), mix(s0.b, s1.b), mix(s0.a, s1.a)));
            }
            t->SetStatus(ImTextureStatus_WantCreate);
            ImGui::RegisterUserTexture(t.get());
            return t;
        }
    }

    void SetMode(int size) { s_size = std::clamp(size, 0, 3); }

    void Init()
    {
        SetMode(vestroia::LoadSettings().subtitles);
        std::thread([] {
            const char* other = getenv("BAKUGAN_SUBTITLES");
            const fs::path dir = other ? fs::path(other) : g_gameRoot.parent_path() / "subtitles";
            static constexpr const char* kFiles[] = { "en", "de", "fr", "es", "it", "nl", "pt-BR" }; // the game's order, from 1
            size_t count = 0;
            for (int i = 0; i < 7; i++)
                if (Lines lines = Read(dir / (std::string(kFiles[i]) + ".txt")); !lines.empty())
                {
                    for (const auto& [file, list] : lines)
                        count += list.size();
                    s_texts[i + 1] = std::move(lines);
                }
            if (s_texts.empty())
                return;
            const fs::path media = g_gameRoot / "media";
            s_pattern = translation::BalloonPattern(translation::GameFile(media, "spani/window/window.dat"), s_patternW, s_patternH);
            if (!translation::MakeLetters(translation::GameFile(media, "font/font.bin"), s_letters))
            {
                LOGW("Subtitles: the game's font could not be read");
                return;
            }
            s_ready = true;
            LOGI("Subtitles: %zu lines, %zu languages", count, s_texts.size());
        }).detach();
    }

    bool Available() { return s_ready; }

    bool Active() { return s_ready && (s_shown > 0 || Find()); }

    void Draw(float x, float y, float w, float h)
    {
        const uint64_t now = GetTickCount64();
        const float dt = s_last && now - s_last < 200 ? float(now - s_last) / 1000 : 0.016f;
        s_last = now;
        const Line* line = Find();
        if (line)
            s_line = line;
        s_shown = std::clamp(s_shown + (line ? dt : -dt) / 0.12f, 0.f, 1.f);
        if (!s_line || s_shown <= 0)
            return;
        if (!s_lettersTexture)
            s_lettersTexture = Texture(s_letters.alpha, s_letters.width, s_letters.height);
        if (!s_shadeTexture)
            s_shadeTexture = Shade();
        if (!s_patternTexture && !s_pattern.empty())
            s_patternTexture = Texture(s_pattern, s_patternW, s_patternH);

        // Sizes for a 1280x720 picture.
        static constexpr float kCaps[] = { 15, 15, 18, 22 }, kWidths[] = { 780, 780, 890, 1040 };
        const int size = std::clamp(int(s_size), 1, 3);
        const float u = std::min(w / 1280, h / 720), caps = kCaps[size], row = caps * 1.62f, side = 46;
        const float wide = kWidths[size];
        std::string who = WithName(s_line->who);
        for (char& c : who) // the game writes the names in the balloons in capitals
            if ((c >= 'a' && c <= 'z') || (uint8_t(c) >= 0xE0 && uint8_t(c) != 0xF7 && uint8_t(c) != 0xFF))
                c = char(c - 32);
        const std::string text = WithName(s_line->text);
        float scale = caps / float(s_letters.baseline - s_letters.capTop);
        std::vector<std::string> rows = Wrap(text, (wide - 2 * side) / scale);
        const int lines = std::max(2, int(rows.size()));
        const float nameH = who.empty() ? 0 : row, tall = 17 + nameH + row * float(lines - 1) + caps + 20;
        const float left = x + (w - wide * u) / 2, bottom = y + h - 26 * u, top = bottom - tall * u;
        const ImVec2 a(left, top), b(left + wide * u, bottom);
        const float round = std::min(34.f, tall / 2) * u, show = s_shown;
        ImDrawList* dl = ImGui::GetForegroundDrawList();

        dl->AddImageRounded(s_shadeTexture->GetTexRef(), a, b, ImVec2(0.5f, 0.5f / 128), ImVec2(0.5f, 1 - 0.5f / 128), Color(255, 255, 255, show), round);
        if (s_patternTexture)
        {
            // The drawing in the game's balloon: on the right, at its natural size, cut by the frame.
            const float ph = (b.y - a.y) - 6 * u, pw = ph * s_patternW / s_patternH * 1.15f, right = b.x - round * 0.55f;
            dl->AddImage(s_patternTexture->GetTexRef(), ImVec2(right - pw, a.y + 3 * u), ImVec2(right, a.y + 3 * u + ph), ImVec2(0, 0), ImVec2(1, 1), Color(150, 225, 255, 0.10f * show));
        }
        dl->AddRect(ImVec2(a.x - u, a.y - u), ImVec2(b.x + u, b.y + u), Color(20, 60, 90, 0.35f * show), round + u, 2 * u);
        dl->AddRect(ImVec2(a.x + 1.75f * u, a.y + 1.75f * u), ImVec2(b.x - 1.75f * u, b.y - 1.75f * u), Color(206, 240, 251, show), round, 3.5f * u);

        const ImU32 shadow = Color(10, 24, 44, 0.85f * show);
        float ty = top + 17 * u;
        scale *= u;
        if (!who.empty())
        {
            Write(dl, who, left + side * u, ty, scale, Color(255, 240, 60, show), shadow);
            ty += row * u;
        }
        for (const std::string& r : rows)
        {
            Write(dl, r, left + side * u, ty, scale, Color(255, 255, 255, show), shadow);
            ty += row * u;
        }
    }
}
