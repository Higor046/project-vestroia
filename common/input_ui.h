// Project Vestroia - keyboard and mouse options and keys drawn with Dear ImGui: used by the launcher page and the pause
// menu pages. Header-only, like pad_glyphs.h.
#pragma once
#include "keyboard.h"
#include "vestroia.h"

#include <imgui.h>

#include <algorithm>
#include <string>
#include <vector>

namespace vestroia::inputui
{
    struct Style
    {
        ImVec4 ink, muted, ok, red;
        ImFont* bold = nullptr;
        float scale = 1.0f; // pixels per 96 dpi pixel
    };

    // ---- drawings: a key cap with its name, a mouse with a button lit ----
    inline float KeyWidth(const std::string& text, float h, ImFont* font)
    {
        return std::max(h, font->CalcTextSizeA(h * 0.56f, FLT_MAX, 0, text.c_str()).x + h * 0.55f);
    }
    inline float DrawKey(ImDrawList* dl, ImVec2 p, float h, const std::string& text, ImFont* font)
    {
        const float w = KeyWidth(text, h, font), r = h * 0.2f, line = std::max(1.0f, h * 0.05f), size = h * 0.56f;
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), IM_COL32(28, 32, 44, 255), r);
        dl->AddRectFilled(ImVec2(p.x + line, p.y + line), ImVec2(p.x + w - line, p.y + h - line), IM_COL32(168, 178, 196, 255), r);
        dl->AddRectFilled(ImVec2(p.x + line, p.y + line), ImVec2(p.x + w - line, p.y + h - line - h * 0.12f), IM_COL32(238, 241, 246, 255), r);
        const ImVec2 t = font->CalcTextSizeA(size, FLT_MAX, 0, text.c_str());
        dl->AddText(font, size, ImVec2(p.x + (w - t.x) / 2, p.y + (h - h * 0.1f - t.y) / 2), IM_COL32(24, 28, 40, 255), text.c_str());
        return w;
    }
    // `lit`: 1 left, 2 right, 3 middle, 0 none.
    inline float DrawMouse(ImDrawList* dl, ImVec2 p, float h, int lit)
    {
        const float w = h * 0.70f, line = std::max(1.0f, h * 0.05f), r = w * 0.46f, split = p.y + h * 0.45f, cx = p.x + w / 2;
        const ImU32 dark = IM_COL32(28, 32, 44, 255), cap = IM_COL32(238, 241, 246, 255), hot = IM_COL32(222, 32, 42, 255);
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), dark, r);
        dl->AddRectFilled(ImVec2(p.x + line, p.y + line), ImVec2(p.x + w - line, p.y + h - line), cap, r);
        if (lit == 1)
            dl->AddRectFilled(ImVec2(p.x + line, p.y + line), ImVec2(cx, split), hot, r, ImDrawFlags_RoundTopLeft);
        if (lit == 2)
            dl->AddRectFilled(ImVec2(cx, p.y + line), ImVec2(p.x + w - line, split), hot, r, ImDrawFlags_RoundTopRight);
        dl->AddLine(ImVec2(p.x + line, split), ImVec2(p.x + w - line, split), dark, line);
        dl->AddLine(ImVec2(cx, p.y + line), ImVec2(cx, split), dark, line);
        const float ww = std::max(1.5f, w * (lit == 3 ? 0.14f : 0.09f));
        dl->AddRectFilled(ImVec2(cx - ww, p.y + h * 0.14f), ImVec2(cx + ww, p.y + h * 0.37f), dark, ww);
        dl->AddRectFilled(ImVec2(cx - ww + line * 0.6f, p.y + h * 0.14f + line * 0.6f), ImVec2(cx + ww - line * 0.6f, p.y + h * 0.37f - line * 0.6f),
                          lit == 3 ? hot : IM_COL32(168, 178, 196, 255), ww);
        return w;
    }

    // ---- how each minigame is played: a line of drawings and words ----
    struct Piece
    {
        keys::Key key = 0; // a key, or a mouse button
        bool mouse = false; // the mouse itself
        const char* text = nullptr;
    };
    inline std::vector<Piece> HowTo(keys::Game g, bool mouse, const keys::Bindings& b)
    {
        auto key = [&](keys::Action a) { return Piece{ b.key[a][0] ? b.key[a][0] : b.key[a][1] }; };
        auto text = [](const char* pt, const char* en) { return Piece{ 0, false, T(pt, en) }; };
        const Piece hand{ 0, true }, left{ keys::kMouseLeft }, right{ keys::kMouseRight }, middle{ keys::kMouseMiddle };
        switch (g)
        {
        case keys::PowerBattle:
            if (mouse)
                return { hand, text("sacudir rápido de um lado para o outro", "shake it quickly from side to side") };
            return { key(keys::LLeft), key(keys::LRight), text("e", "and"), key(keys::RLeft), key(keys::RRight), text("alternar rápido", "back and forth, quickly") };
        case keys::ShootingBattle:
            if (mouse)
                return { hand, text("apontar para o símbolo", "point at the symbol"), left, text("atirar", "shoot") };
            return { key(keys::LUp), key(keys::LLeft), key(keys::LDown), key(keys::LRight), text("mirar", "aim"), key(keys::Hit), text("atirar", "shoot") };
        case keys::TimingBattle:
            if (mouse)
                return { left, text("= X", "= X"), right, text("= A", "= A"), middle, text("= analógico", "= stick") };
            return { key(keys::Hit2), text("= X", "= X"), key(keys::Hit), text("= A", "= A"), key(keys::LUp), key(keys::LLeft), key(keys::LDown), key(keys::LRight),
                     text("= analógico", "= stick") };
        default:
            if (mouse)
                return { hand, text("virar", "steer"), left, text("acelerar", "gas"), right, text("frear", "brake") };
            return { key(keys::Gas), text("acelerar", "gas"), key(keys::Brake), text("frear", "brake"), key(keys::SteerLeft), key(keys::SteerRight), text("virar", "steer"),
                     key(keys::SharpLeft), key(keys::SharpRight), text("curva fechada", "sharp turn") };
        }
    }
    inline void DrawPieces(const std::vector<Piece>& pieces, const Style& st)
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = 25 * st.scale, size = ImGui::GetFontSize() * 0.86f, x0 = p.x;
        ImFont* font = ImGui::GetFont();
        for (const Piece& piece : pieces)
            if (piece.text)
            {
                dl->AddText(font, size, ImVec2(p.x, p.y + (h - size) / 2), ImGui::GetColorU32(st.muted), piece.text);
                p.x += font->CalcTextSizeA(size, FLT_MAX, 0, piece.text).x + 12 * st.scale;
            }
            else if (piece.mouse || piece.key & keys::kMouse)
                p.x += DrawMouse(dl, p, h, piece.mouse ? 0 : piece.key & 0xF) + 5 * st.scale;
            else if (piece.key)
                p.x += DrawKey(dl, p, h, keys::KeyCap(piece.key), st.bold) + 4 * st.scale;
        ImGui::Dummy(ImVec2(p.x - x0, h));
    }

    // Two choices side by side, `now` lit (-1: neither). Returns the one just picked, or -1.
    inline int Choice(const char* id, int now, const char* a, const char* b, float width, const Style& st)
    {
        int picked = -1;
        ImGui::PushID(id);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4 * st.scale, 0));
        for (int i = 0; i < 2; i++)
        {
            const bool on = now == i;
            if (on)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, st.red);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.925f, 0.200f, 0.220f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
            }
            if (ImGui::Button(i ? b : a, ImVec2((width - 4 * st.scale) / 2, 0)) && !on)
                picked = i;
            if (on)
                ImGui::PopStyleColor(3);
            if (!i)
                ImGui::SameLine();
        }
        ImGui::PopStyleVar();
        ImGui::PopID();
        return picked;
    }

    // Minigames and steering: keyboard or mouse, with what to press.
    inline bool Games(keys::Options& o, const keys::Bindings& b, const Style& st)
    {
        bool changed = false;
        const float width = 230 * st.scale;
        // The minigames at once; steering keeps its own choice. With a mixture neither side is lit.
        {
            constexpr int kMinigames = keys::Driving;
            const int count = int(std::count(o.mouse, o.mouse + kMinigames, true));
            ImGui::AlignTextToFramePadding();
            ImGui::PushFont(st.bold, 0.0f);
            ImGui::TextUnformatted(T("Todos os minigames", "Every minigame"));
            ImGui::PopFont();
            ImGui::SameLine(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - width);
            const int now = count == 0 ? 0 : count == kMinigames ? 1 : -1;
            if (const int picked = Choice("all", now, T("Teclado", "Keyboard"), "Mouse", width, st); picked >= 0)
            {
                std::fill_n(o.mouse, kMinigames, picked == 1);
                changed = true;
            }
        }
        ImGui::Spacing();
        ImGui::Separator();
        for (int g = 0; g < keys::kGames; g++)
        {
            const keys::Game game = keys::Game(g);
            ImGui::Spacing();
            ImGui::AlignTextToFramePadding();
            ImGui::PushFont(st.bold, 0.0f);
            ImGui::TextUnformatted(keys::GameName(game));
            ImGui::PopFont();
            ImGui::SameLine(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - width);
            if (const int picked = Choice(keys::GameName(game), o.mouse[g], T("Teclado", "Keyboard"), "Mouse", width, st); picked >= 0)
                o.mouse[g] = picked == 1, changed = true;
            DrawPieces(HowTo(game, o.mouse[g], b), st);
        }
        return changed;
    }

    inline bool General(keys::Options& o, float sliderWidth, const Style& st)
    {
        bool changed = ImGui::Checkbox(T("Jogar com teclado e mouse", "Play with keyboard and mouse"), &o.enabled);
        ImGui::BeginDisabled(!o.enabled);
        changed |= ImGui::Checkbox(T("Teclado = jogador 1, controles = jogadores 2 a 4", "Keyboard = player 1, controllers = players 2 to 4"), &o.separate);
        ImGui::SetNextItemWidth(sliderWidth);
        changed |= ImGui::SliderInt(T("Sensibilidade do mouse", "Mouse sensitivity"), &o.sensitivity, 10, 300, "%d%%", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetNextItemWidth(sliderWidth);
        changed |= ImGui::SliderInt(T("Sensibilidade no zoom", "Sensitivity while zooming"), &o.zoomSensitivity, 10, 300, "%d%%", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::Checkbox(T("Inverter o eixo vertical da mira", "Invert the vertical axis of the aim"), &o.invertY);
        ImGui::EndDisabled();
        return changed;
    }

    // The list of keys: click one, press the new one.
    class KeyList
    {
    public:
        bool Draw(keys::Bindings& b, const Style& st)
        {
            bool changed = false;
            if (m_action >= 0)
            {
                if (const keys::Key k = keys::TakeCaptured())
                {
                    const keys::Key old = b.key[m_action][m_slot];
                    const int other = keys::Assign(b, keys::Action(m_action), m_slot, k);
                    m_note = other < 0 ? "" : std::string(T("Tecla já usada: \"", "Key already in use: \"")) + keys::ActionName(keys::Action(other)) +
                                                  T("\" ficou com ", "\" now has ") + (old ? keys::KeyName(old) : T("nenhuma tecla", "no key")) + ".";
                    changed = old != k;
                    m_action = -1;
                }
                else if (!keys::Capturing())
                    m_action = -1;
            }
            const float gap = ImGui::GetStyle().ItemSpacing.x;
            int group = -1;
            for (int a = 0; a < keys::kActions; a++)
            {
                const keys::Action action = keys::Action(a);
                if (int(keys::GroupOf(action)) != group)
                {
                    if (group >= 0)
                        ImGui::Spacing();
                    group = int(keys::GroupOf(action));
                    ImGui::PushFont(st.bold, 0.0f);
                    ImGui::TextColored(st.red, "%s", keys::GroupName(keys::Group(group)));
                    ImGui::PopFont();
                }
                ImGui::PushID(a);
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(keys::ActionName(action));
                const float width = 176 * st.scale;
                ImGui::SameLine(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - 2 * width - gap);
                for (int slot = 0; slot < keys::kSlots; slot++)
                {
                    ImGui::PushID(slot);
                    const bool waiting = m_action == a && m_slot == slot;
                    if (waiting)
                        ImGui::PushStyleColor(ImGuiCol_Button, st.red), ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
                    const std::string label = waiting ? T("Aperte...", "Press...") : keys::KeyName(b.key[a][slot]);
                    if (ImGui::Button((label + "##key").c_str(), ImVec2(width, 0)) && !keys::Capturing())
                    {
                        m_action = a;
                        m_slot = slot;
                        m_note.clear();
                        keys::StartCapture();
                    }
                    if (waiting)
                        ImGui::PopStyleColor(2);
                    ImGui::PopID();
                    if (slot + 1 < keys::kSlots)
                        ImGui::SameLine();
                }
                ImGui::PopID();
            }
            return changed;
        }
        void Cancel()
        {
            keys::CancelCapture();
            m_action = -1;
            m_note.clear();
        }
        const std::string& Note() const { return m_note; } // what a swap did
        bool Waiting() const { return m_action >= 0; }

    private:
        int m_action = -1, m_slot = 0;
        std::string m_note;
    };
}
