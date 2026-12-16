// Project Vestroia - "achievement unlocked" notice (see achievement_toast.h).
#include "achievement_toast.h"
#include "../common.h"
#include "../kernel/game_achievements.h"
#include "achievement_ui.h"
#include "vestroia.h"

#include <atomic>
#include <cmath>
#include <deque>
#include <mutex>
#include <string>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace rt
{
    void HostAudioPlayChime();
}

namespace rt::gpu::toast
{
    namespace va = vestroia::achievements;
    namespace
    {
        std::mutex s_mutex;
        std::deque<uint32_t> s_queue;
        std::atomic<int> s_pending{ 0 }; // queued + on screen
        std::atomic<bool> s_enabled{ true };
        std::atomic<int> s_language{ 0 };
        std::deque<uint32_t> s_test;
        std::atomic<uint64_t> s_testAt{ 0 };
        va::Icons s_icons;

        // On screen (presenter only).
        uint32_t s_id = 0;
        double s_time = 0;
        uint64_t s_last = 0;
        bool s_chime = false;

        constexpr double kOut = 4.75, kEnd = 5.03, kNext = 5.2;

        float Range(double t, double from, double length) { return float(std::clamp((t - from) / length, 0.0, 1.0)); }
        float EaseOut(float t) { return 1 - (1 - t) * (1 - t) * (1 - t); }

        // Height over the resting place while falling in (0 = there): drop, then two small bounces.
        float Fall(double t)
        {
            if (t < 0.30)
            {
                float f = float(t / 0.30);
                return -170 * (1 - f * f);
            }
            auto bounce = [&](double from, double length, float height) {
                float f = float((t - from) / length) * 2 - 1;
                return -height * (1 - f * f);
            };
            if (t < 0.48)
                return bounce(0.30, 0.18, 22);
            if (t < 0.58)
                return bounce(0.48, 0.10, 5);
            return 0;
        }

        // The sphere's two halves sliding apart, cut by the circle: vertical strips of the picture.
        void DrawShell(ImDrawList* dl, ImVec2 c, float r, float shift)
        {
            constexpr int kStrips = 44;
            for (int half = 0; half < 2; half++)
                for (int i = 0; i < kStrips; i++)
                {
                    float x0 = float(i) / kStrips, x1 = float(i + 1) / kStrips; // of the half, from the outer edge to the middle
                    if (half)
                        x0 = -1 + float(i) / kStrips, x1 = -1 + float(i + 1) / kStrips;
                    // Left half: screen -1..0 shows the picture at x + shift; right half: x - shift.
                    float s0 = half ? -x1 : -1 + x0, s1 = half ? -x0 : -1 + x1;
                    float u0 = half ? s0 - shift : s0 + shift, u1 = half ? s1 - shift : s1 + shift;
                    if (half ? u0 < 0 : u1 > 0)
                        continue;
                    float mid = (s0 + s1) / 2, chord = std::sqrt(std::max(1 - mid * mid, 0.0f));
                    dl->AddImage(s_icons.Texture(), ImVec2(c.x + s0 * r, c.y - chord * r), ImVec2(c.x + s1 * r, c.y + chord * r),
                                 s_icons.SphereUv((u0 + 1) / 2, (1 - chord) / 2), s_icons.SphereUv((u1 + 1) / 2, (1 + chord) / 2));
                }
        }
    }

    void Init()
    {
        vestroia::Settings settings = vestroia::LoadSettings();
        s_enabled = settings.achievementPopup;
        s_language = settings.achievementLanguage;
        if (const char* v = getenv("BAKUGAN_ACHIEVEMENT_TEST"))
        {
            char* end = nullptr;
            double at = strtod(v, &end);
            while (end && (*end == ':' || *end == ','))
                if (uint32_t id = uint32_t(strtoul(end + 1, &end, 10)))
                    s_test.push_back(id);
            if (!s_test.empty())
                s_testAt = GetTickCount64() + uint64_t(std::max(at, 0.0) * 1000) + 1;
            LOGI("Achievements: test notices (%zu) after %.1f s", s_test.size(), at);
        }
    }

    void SetEnabled(bool on) { s_enabled = on; }
    void SetLanguage(int setting) { s_language = setting; }

    void Push(uint32_t id)
    {
        if (!s_enabled)
            return;
        std::lock_guard lock(s_mutex);
        s_queue.push_back(id);
        s_pending++;
    }

    bool Active()
    {
        uint64_t at = s_testAt;
        if (at && GetTickCount64() >= at && s_testAt.compare_exchange_strong(at, 0))
            for (uint32_t id : s_test)
                Push(id);
        return s_pending > 0 && achievements::GetAtlas();
    }

    const va::Icons& GameIcons()
    {
        if (!s_icons.Ready())
            if (const va::Atlas* atlas = achievements::GetAtlas())
                s_icons.Create(*atlas);
        return s_icons;
    }

    void Draw(float x, float y, float w, float h, ImFont* body, ImFont* bold)
    {
        // Own clock: it stops while nothing is presented (pause menu, loading), so a notice is never missed.
        uint64_t now = GetTickCount64();
        double dt = s_last && now - s_last < 100 ? double(now - s_last) / 1000 : 0.016;
        s_last = now;
        if (!s_id || s_time >= kNext)
        {
            if (s_id)
            {
                s_id = 0;
                s_pending--;
            }
            std::lock_guard lock(s_mutex);
            if (s_queue.empty())
                return;
            s_id = s_queue.front();
            s_queue.pop_front();
            s_time = 0;
            s_chime = false;
        }
        else
            s_time += dt;
        const va::Catalog& catalog = achievements::GetCatalog();
        const va::Item* item = catalog.Find(s_id);
        if (!item || !GameIcons().Ready())
        {
            s_time = kNext; // unknown id (test variable): skip
            return;
        }
        double t = s_time;
        if (t >= 0.62 && !s_chime)
        {
            s_chime = true;
            HostAudioPlayChime();
        }
        if (t >= kEnd)
            return;

        // Sizes for a 1280x720 picture.
        va::Language language = va::ResolveLanguage(s_language);
        float out = Range(t, kOut, kEnd - kOut);
        float u = std::min(w / 1280, h / 720), alpha = 1 - out;
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        auto color = [&](int r, int g, int b, float a) { return IM_COL32(r, g, b, int(std::clamp(a * alpha, 0.0f, 1.0f) * 255)); };
        const char* title = va::UnlockedTitle(language);
        std::string name = va::TextOf(*item, language).name, points = std::to_string(item->points) + " G";
        const float titleSize = 16 * u, nameSize = 23 * u, pointsSize = 20 * u;
        float titleW = body->CalcTextSizeA(titleSize, FLT_MAX, 0, title).x, nameW = bold->CalcTextSizeA(nameSize, FLT_MAX, 0, name.c_str()).x;
        float pointsW = bold->CalcTextSizeA(pointsSize, FLT_MAX, 0, points.c_str()).x;
        float ball = 44 * u, barH = 72 * u;
        float barW = std::max(400 * u, 100 * u + std::max(titleW, nameW) + 22 * u + pointsW + 28 * u);
        float fit = std::min(1.0f, w * 0.92f / barW); // very long names: everything a little smaller
        if (fit < 1)
            u *= fit, ball *= fit, barH *= fit, barW *= fit;
        float cx = x + w / 2, cy = y + 70 * u;

        float open = EaseOut(Range(t, 0.78, 0.36)), shell = Range(t, 0.62, 0.26);
        shell *= shell;
        // Bar, growing from the middle.
        float half = barW / 2 * open;
        if (half > ball * 0.5f)
        {
            ImVec2 a(cx - half, cy - barH / 2), b(cx + half, cy + barH / 2);
            for (int i = 3; i >= 1; i--) // soft shadow
                dl->AddRectFilled(ImVec2(a.x - i * 2 * u, a.y + i * u), ImVec2(b.x + i * 2 * u, b.y + i * 3 * u), color(0, 0, 0, 0.13f), barH / 2 + i * 2 * u);
            dl->AddRectFilled(a, b, color(23, 22, 27, 0.95f), barH / 2);
            dl->AddRect(a, b, color(255, 255, 255, 0.20f), barH / 2, 2 * u);
            float text = Range(t, 1.06, 0.22);
            if (text > 0)
            {
                float tx = a.x + 100 * u;
                dl->AddText(body, titleSize * fit, ImVec2(tx, cy - 25 * u), color(255, 142, 142, text), title);
                dl->AddText(bold, nameSize * fit, ImVec2(tx, cy - 6 * u), color(255, 255, 255, text), name.c_str());
                dl->AddText(bold, pointsSize * fit, ImVec2(b.x - 26 * u - pointsW * fit, cy - pointsSize * fit * 0.66f), color(255, 255, 255, text), points.c_str());
            }
        }
        // Sphere: falls in, opens to the icon and moves to the left end of the bar.
        ImVec2 c(cx - (barW / 2 - ball + 4 * u) * open, cy + Fall(t) * u);
        dl->AddCircleFilled(ImVec2(c.x, c.y + 3 * u), ball + 2 * u, color(0, 0, 0, 0.35f), 64);
        dl->AddCircleFilled(c, ball, color(42, 32, 35, 1), 64);
        float r = ball - 3 * u;
        int index = int(item - catalog.items.data());
        s_icons.Draw(dl, index, false, ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), r, color(255, 255, 255, 1));
        if (shell < 1)
            DrawShell(dl, c, r, shell);
        dl->AddCircle(c, ball - 1.5f * u, color(255, 255, 255, 1), 64, 4 * u);
    }
}
