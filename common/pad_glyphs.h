// Project Vestroia - controller button icons drawn with Dear ImGui (no image assets): PlayStation
// style (cross / circle / square / triangle with a coloured ring on a dark disc, as in the game) or Xbox style (coloured A / B / X / Y).
// Header-only; used by the launcher and the in-game menu.
#pragma once
#include <imgui.h>

#include <algorithm>

#include "gamepad.h"
#include "vestroia.h"

namespace vestroia::glyph
{
    // Positional, like the XInput layout: South = A / cross, East = B / circle, West = X / square,
    // North = Y / triangle.
    enum class Button { South, East, West, North, Start, Back };

    // settings.ini [input] icons: 0 auto (controller used last), 1 Xbox, 2 PlayStation, 3 keyboard and mouse (the game's pictures; here
    // the controller in use).
    inline bool PlayStation(int iconsSetting)
    {
        if (iconsSetting == 2)
            return true;
        if (iconsSetting == 1)
            return false;
        return pad::LastUsedKind() == pad::Kind::PlayStation;
    }

    // Draws the icon centered on `c` with radius `r`. Start/Back are pills (wider than 2r).
    inline void Draw(ImDrawList* dl, ImVec2 c, float r, Button b, bool ps, ImFont* font = nullptr)
    {
        if (!font)
            font = ImGui::GetFont();
        if (b == Button::Start || b == Button::Back)
        {
            const char* label = b == Button::Start ? (ps ? "OPTIONS" : "START") : (ps ? "SHARE" : "BACK");
            float size = r * 0.85f;
            ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, label);
            float w = std::max(ts.x + r, r * 2.0f);
            ImVec2 p0(c.x - w / 2, c.y - r * 0.72f), p1(c.x + w / 2, c.y + r * 0.72f);
            if (ps)
            {
                // Same look as the in-game icons: OPTIONS light filled pill, SHARE outlined pill.
                bool filled = b == Button::Start;
                dl->AddRectFilled(p0, p1, filled ? IM_COL32(182, 200, 222, 255) : IM_COL32(28, 32, 44, 255), r);
                dl->AddRect(p0, p1, IM_COL32(182, 200, 222, 255), r, std::max(1.0f, r * 0.12f));
                dl->AddText(font, size, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), filled ? IM_COL32(28, 32, 44, 255) : IM_COL32(226, 236, 250, 255), label);
                return;
            }
            dl->AddRectFilled(p0, p1, IM_COL32(40, 40, 46, 255), r);
            dl->AddText(font, size, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), IM_COL32(255, 255, 255, 255), label);
            return;
        }
        if (ps)
        {
            // Dark disc, thin ring and symbol in the button's colour (cross / circle / square / triangle).
            static const ImU32 kPs[4] = { IM_COL32(146, 156, 220, 255), IM_COL32(234, 86, 96, 255), IM_COL32(230, 116, 168, 255), IM_COL32(40, 200, 176, 255) };
            dl->AddCircleFilled(c, r, IM_COL32(28, 32, 44, 255));
            dl->AddCircle(c, r - std::max(0.6f, r * 0.055f), kPs[int(b)], 0, std::max(1.0f, r * 0.11f));
            float s = r * 0.46f, t = std::max(1.5f, r * 0.17f);
            switch (b)
            {
            case Button::South: // cross
            {
                ImU32 col = kPs[0];
                dl->AddLine(ImVec2(c.x - s, c.y - s), ImVec2(c.x + s, c.y + s), col, t);
                dl->AddLine(ImVec2(c.x - s, c.y + s), ImVec2(c.x + s, c.y - s), col, t);
                break;
            }
            case Button::East: // circle
                dl->AddCircle(c, s * 1.0f, kPs[1], 0, t);
                break;
            case Button::West: // square
                dl->AddRect(ImVec2(c.x - s * 0.92f, c.y - s * 0.92f), ImVec2(c.x + s * 0.92f, c.y + s * 0.92f), kPs[2], 0.0f, t);
                break;
            case Button::North: // triangle
                dl->AddTriangle(ImVec2(c.x, c.y - s * 1.1f), ImVec2(c.x - s * 1.12f, c.y + s * 0.82f), ImVec2(c.x + s * 1.12f, c.y + s * 0.82f),
                                kPs[3], t);
                break;
            default:
                break;
            }
            return;
        }
        static const ImU32 kXbox[4] = { IM_COL32(84, 170, 60, 255), IM_COL32(222, 58, 48, 255), IM_COL32(48, 118, 222, 255), IM_COL32(236, 180, 30, 255) };
        static const char* kLetters[4] = { "A", "B", "X", "Y" };
        int i = int(b);
        dl->AddCircleFilled(c, r, kXbox[i]);
        float size = r * 1.25f;
        ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, kLetters[i]);
        dl->AddText(font, size, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), IM_COL32(255, 255, 255, 255), kLetters[i]);
    }

    // Icon + label as one ImGui item on the current line (e.g. "(x) Select").
    inline void Hint(Button b, const char* label, bool ps, float r, ImFont* bold = nullptr)
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 p = ImGui::GetCursorScreenPos();
        float lineH = ImGui::GetTextLineHeight();
        float w = r * 2.0f;
        if (b == Button::Start || b == Button::Back)
        {
            ImFont* f = bold ? bold : ImGui::GetFont();
            const char* text = b == Button::Start ? (ps ? "OPTIONS" : "START") : (ps ? "SHARE" : "BACK");
            w = std::max(f->CalcTextSizeA(r * 0.85f, FLT_MAX, 0.0f, text).x + r, r * 2.0f);
        }
        float h = std::max(lineH, r * 2.0f);
        Draw(dl, ImVec2(p.x + w / 2, p.y + h / 2), r, b, ps, bold);
        ImGui::Dummy(ImVec2(w, h));
        ImGui::SameLine(0, r * 0.5f);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (h - lineH) / 2);
        ImGui::TextUnformatted(label);
    }
}
