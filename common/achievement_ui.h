// Project Vestroia - achievement list drawn with Dear ImGui: used by the launcher page and the pause menu page.
// Header-only, like pad_glyphs.h.
#pragma once
#include "achievements.h"
#include "vestroia.h"

#include <imgui.h>
#include <imgui_internal.h> // RegisterUserTexture

#include <algorithm>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

namespace vestroia::achievements
{
    // The atlas as a texture of the current ImGui context (the backend uploads it).
    class Icons
    {
    public:
        void Create(const Atlas& atlas)
        {
            if (atlas.rgba.empty())
                return;
            m_rows = atlas.rows, m_width = atlas.width, m_height = atlas.height, m_sphereY = atlas.sphereY;
            m_texture = std::make_unique<ImTextureData>();
            m_texture->Create(ImTextureFormat_RGBA32, atlas.width, atlas.height);
            memcpy(m_texture->Pixels, atlas.rgba.data(), atlas.rgba.size());
            m_texture->UseColors = true;
            m_texture->SetStatus(ImTextureStatus_WantCreate);
            ImGui::RegisterUserTexture(m_texture.get());
        }
        bool Ready() const { return m_texture != nullptr; }
        ImTextureRef Texture() const { return m_texture->GetTexRef(); }
        // `index` in catalog order.
        void Draw(ImDrawList* dl, int index, bool locked, ImVec2 p0, ImVec2 p1, float rounding, ImU32 tint = IM_COL32_WHITE) const
        {
            if (!m_texture)
                return;
            float x = float(index % kColumns * kIcon), y = float((index / kColumns + (locked ? m_rows : 0)) * kIcon);
            dl->AddImageRounded(Texture(), p0, p1, Uv(x + 0.5f, y + 0.5f), Uv(x + kIcon - 0.5f, y + kIcon - 0.5f), tint, rounding);
        }
        // Point of the sphere picture, 0..1 in each direction.
        ImVec2 SphereUv(float x, float y) const { return Uv(std::clamp(x, 0.004f, 0.996f) * kSphere, m_sphereY + std::clamp(y, 0.004f, 0.996f) * kSphere); }

    private:
        ImVec2 Uv(float x, float y) const { return ImVec2(x / m_width, y / m_height); }
        std::unique_ptr<ImTextureData> m_texture;
        int m_rows = 0, m_width = 1, m_height = 1, m_sphereY = 0;
    };

    struct UiStyle
    {
        ImVec4 ink, muted, ok, red, track, line, rowHover;
        ImFont* bold = nullptr;
        float scale = 1.0f; // pixels per 96 dpi pixel
        float icon = 56.0f; // list icon size (unscaled)
    };

    inline int UnlockedPoints(const Catalog& catalog, const Unlocked& unlocked, int* count = nullptr)
    {
        int points = 0, n = 0;
        for (const Item& item : catalog.items)
            if (unlocked.count(item.id))
                points += item.points, n++;
        if (count)
            *count = n;
        return points;
    }

    // "9 of 48  [=====     ]  125 G of 1000"
    inline void DrawSummary(const Catalog& catalog, const Unlocked& unlocked, const UiStyle& st)
    {
        int count = 0, points = UnlockedPoints(catalog, unlocked, &count), total = int(catalog.items.size());
        const char* of = T("de", "of");
        float big = ImGui::GetStyle().FontSizeBase * 1.4f, gap = 8 * st.scale;
        auto number = [&](const std::string& value, const std::string& rest) {
            float y = ImGui::GetCursorPosY();
            ImGui::PushFont(st.bold, big);
            float lineBig = ImGui::GetTextLineHeight();
            ImGui::TextUnformatted(value.c_str());
            ImGui::PopFont();
            ImGui::SameLine(0, gap);
            ImGui::SetCursorPosY(y + (lineBig - ImGui::GetTextLineHeight()) * 0.75f);
            ImGui::TextColored(st.muted, "%s", rest.c_str());
        };
        std::string a = std::to_string(count), aRest = std::string(of) + " " + std::to_string(total);
        std::string b = std::to_string(points) + " G", bRest = std::string(of) + " " + std::to_string(catalog.points);
        ImGui::PushFont(st.bold, big);
        float wideB = ImGui::CalcTextSize(b.c_str()).x;
        ImGui::PopFont();
        wideB += gap + ImGui::CalcTextSize(bRest.c_str()).x;
        float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x, y = ImGui::GetCursorPosY();
        number(a, aRest);
        ImGui::SameLine(0, 22 * st.scale);
        float barX = ImGui::GetCursorPosX();
        ImGui::SetCursorPosY(y);
        ImVec2 p = ImGui::GetCursorScreenPos();
        float lineH = ImGui::GetTextLineHeight() * 1.4f, h = 13 * st.scale, w = std::max(right - wideB - 22 * st.scale - barX, 10.0f);
        ImVec2 q(p.x, p.y + (lineH - h) / 2);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(q, ImVec2(q.x + w, q.y + h), ImGui::GetColorU32(st.track), h / 2);
        if (count)
            dl->AddRectFilled(q, ImVec2(q.x + std::max(w * count / std::max(total, 1), h), q.y + h), ImGui::GetColorU32(st.red), h / 2);
        ImGui::Dummy(ImVec2(w, lineH));
        ImGui::SameLine(0, 0);
        ImGui::SetCursorPos(ImVec2(right - wideB, y));
        number(b, bRest);
    }

    // Filter buttons: 0 all, 1 unlocked, 2 missing. Returns true when changed. `width` 0 = natural size.
    inline bool DrawFilter(int& filter, const Catalog& catalog, const Unlocked& unlocked, const UiStyle& st, float height)
    {
        int count = 0, total = int(catalog.items.size());
        UnlockedPoints(catalog, unlocked, &count);
        const char* names[] = { T("Todas", "All"), T("Conquistadas", "Unlocked"), T("Faltam", "Missing") };
        const int numbers[] = { total, count, total - count };
        bool changed = false;
        for (int i = 0; i < 3; i++)
        {
            if (i)
                ImGui::SameLine(0, 8 * st.scale);
            bool on = filter == i;
            if (on)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, st.red);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, st.red);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, st.red);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
            }
            std::string label = std::string(names[i]) + " (" + std::to_string(numbers[i]) + ")###filter" + std::to_string(i);
            if (ImGui::Button(label.c_str(), ImVec2(0, height)) && !on)
                filter = i, changed = true;
            if (on)
                ImGui::PopStyleColor(4);
        }
        return changed;
    }

    // Rows (icon, name, text, points, date), unlocked first, newest first. Draws in the current window.
    inline void DrawList(const Catalog& catalog, const Unlocked& unlocked, const Icons& icons, int filter, Language language, const UiStyle& st)
    {
        struct Row { int index; int64_t time; };
        std::vector<Row> rows;
        for (int i = 0; i < int(catalog.items.size()); i++)
        {
            auto it = unlocked.find(catalog.items[i].id);
            bool have = it != unlocked.end();
            if (filter == 0 || (filter == 1) == have)
                rows.push_back({ i, have ? std::max<int64_t>(it->second, 0) : -1 });
        }
        std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.time > b.time; });
        if (rows.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, st.muted);
            ImGui::TextWrapped("%s", filter == 1 ? T("Nenhuma ainda. Cumpra um objetivo no jogo para ganhar a primeira.", "None yet. Meet a goal in the game to get the first one.")
                                                 : T("Você já tem todas!", "You have them all!"));
            ImGui::PopStyleColor();
            return;
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        float pad = 10 * st.scale, gap = 14 * st.scale, icon = st.icon * st.scale, line = ImGui::GetTextLineHeight();
        float wide = ImGui::GetContentRegionAvail().x;
        const char* lockedText = T("Bloqueada", "Locked");
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, st.rowHover);
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, st.rowHover);
        for (size_t n = 0; n < rows.size(); n++)
        {
            const Item& item = catalog.items[rows[n].index];
            bool have = rows[n].time >= 0;
            const Text& text = TextOf(item, language);
            std::string points = std::to_string(item.points) + " G", date = have ? "" : lockedText;
            if (rows[n].time > 0)
            {
                char buffer[32] = {};
                time_t t = time_t(rows[n].time);
                tm local = {};
                if (localtime_s(&local, &t) == 0)
                    strftime(buffer, sizeof(buffer), T("%d/%m/%Y", "%Y-%m-%d"), &local);
                date = buffer;
            }
            float right = std::max(ImGui::CalcTextSize(date.c_str()).x, 60 * st.scale);
            float textX = pad + icon + gap, textW = wide - textX - right - gap - pad;
            const std::string& detail = have ? text.unlocked : text.howTo;
            float detailH = ImGui::CalcTextSize(detail.c_str(), nullptr, false, textW).y;
            float textH = line * 1.15f + detailH, rowH = std::max(icon, textH) + 2 * pad;
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushID(int(item.id));
            ImGui::Selectable("##row", false, 0, ImVec2(wide, rowH)); // focus for the controller / keyboard, which scrolls
            ImGui::PopID();
            if (!ImGui::IsItemVisible())
                continue;
            if (n)
                dl->AddLine(ImVec2(p.x + pad, p.y), ImVec2(p.x + wide - pad, p.y), ImGui::GetColorU32(st.line), 1.0f);
            ImVec2 a(p.x + pad, p.y + (rowH - icon) / 2);
            icons.Draw(dl, rows[n].index, !have, a, ImVec2(a.x + icon, a.y + icon), 8 * st.scale, have ? IM_COL32_WHITE : IM_COL32(255, 255, 255, 120));
            float y = p.y + (rowH - textH) / 2, x = p.x + textX, end = p.x + wide - pad;
            float size = ImGui::GetFontSize();
            dl->AddText(st.bold, size, ImVec2(x, y), ImGui::GetColorU32(have ? st.ink : st.muted), text.name.c_str());
            dl->AddText(ImGui::GetFont(), size, ImVec2(x, y + line * 1.15f), ImGui::GetColorU32(st.muted), detail.c_str(), nullptr, textW);
            float ry = p.y + (rowH - line * 2.15f) / 2;
            float pw = st.bold->CalcTextSizeA(size, FLT_MAX, 0, points.c_str()).x;
            dl->AddText(st.bold, size, ImVec2(end - pw, ry), ImGui::GetColorU32(have ? st.ink : st.muted), points.c_str());
            dl->AddText(ImVec2(end - ImGui::CalcTextSize(date.c_str()).x, ry + line * 1.15f), ImGui::GetColorU32(have ? st.ok : st.muted), date.c_str());
        }
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar();
    }
}
