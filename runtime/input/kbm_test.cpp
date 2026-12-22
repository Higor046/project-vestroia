// Scripted keyboard and mouse (see kbm_test.h).
#include "kbm_test.h"

#include "../common.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace rt::kbm::test
{
    namespace
    {
        struct Step { double when; char what, sign; float a, b; };

        // Seconds since the process started, like BAKUGAN_INPUT_SCRIPT.
        double Now()
        {
            static const auto start = std::chrono::steady_clock::now() - std::chrono::milliseconds([] {
                FILETIME created, e, k, u, now;
                GetProcessTimes(GetCurrentProcess(), &created, &e, &k, &u);
                GetSystemTimeAsFileTime(&now);
                auto v = [](FILETIME f) { return uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime; };
                return int64_t(v(now) - v(created)) / 10000;
            }());
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        }

        std::vector<Step> Parse(const std::string& text)
        {
            std::vector<Step> s;
            for (size_t at = 0; at < text.size();)
            {
                const size_t end = std::min(text.find(',', at), text.size());
                const std::string item = text.substr(at, end - at);
                at = end + 1;
                const size_t colon = item.find(':');
                if (colon == std::string::npos || colon + 2 > item.size())
                    continue;
                Step step{ atof(item.c_str()), item[colon + 1], '+', 0, 0 };
                std::string rest = item.substr(colon + 2);
                if ((step.what == 'k' || step.what == 'b') && !rest.empty())
                {
                    step.sign = rest[0];
                    rest = rest.substr(1);
                }
                step.a = float(atof(rest.c_str()));
                if (const size_t semi = rest.find(';'); semi != std::string::npos)
                    step.b = float(atof(rest.c_str() + semi + 1));
                s.push_back(step);
            }
            return s;
        }

        constexpr int kSpace = 0x39, kW = 0x11, kA = 0x1E, kS = 0x1F, kD = 0x20, kUp = 0x148, kDown = 0x150, kLeft = 0x14B, kRight = 0x14D;
        constexpr int kClick = 0x201;

        // Plays by itself: good enough to reach every part of a battle.
        void Play(Context c, bool mouse)
        {
            static Context last = Context::Menu;
            static int f = 0; // frames in this situation
            if (c != last)
            {
                for (int k : { kSpace, kW, kA, kS, kD, kUp, kDown, kLeft, kRight, kClick })
                    Key(k, false);
                last = c;
                f = 0;
            }
            f++;
            const int ok = mouse ? kClick : kSpace;
            auto tap = [&](int key, int at, int period) {
                if (f % period == at)
                    Key(key, true);
                if (f % period == at + 3)
                    Key(key, false);
            };
            switch (c)
            {
            case Context::Menu: tap(kDown, 20, 50); tap(kSpace, 35, 50); break;
            case Context::Gate:
                if (mouse && f % 60 == 10)
                    Point(640, 360);
                tap(ok, 40, 60);
                break;
            case Context::Aim:
            {
                // BAKUGAN_KBM_AIM_WAIT=<frames>: stay that long on the aim (to look at its buttons).
                static const int wait = getenv("BAKUGAN_KBM_AIM_WAIT") ? atoi(getenv("BAKUGAN_KBM_AIM_WAIT")) : 45;
                if (mouse)
                    Motion(f < 30 ? 3.0f : 0.0f, 0);
                tap(ok, wait, wait + 15);
                break;
            }
            case Context::Pick:
                if (mouse && f == 20)
                    Point(642, 388);
                tap(ok, 40, 60);
                break;
            case Context::Power:
                if (f == 10)
                    Key(ok, true);
                if (f == 45)
                    Key(ok, false);
                break;
            case Context::Drive:
                if (!mouse)
                    tap(f / 60 % 2 ? kA : kD, 10, 60);
                else if (f % 30 == 0)
                    Motion(f / 60 % 2 ? 40.0f : -40.0f, 0);
                break;
            case Context::Intercept:
                if (mouse)
                    Point(640 + float(f % 100), 360);
                tap(ok, 10, 20);
                break;
            case Context::PowerBattle:
                if (mouse)
                    Motion(f / 3 % 2 ? 40.0f : -40.0f, 0);
                else
                    for (int k : { kA, kD, kLeft, kRight })
                        Key(k, (k == kA || k == kLeft) == (f / 3 % 2 == 0));
                break;
            case Context::Shooting:
            {
                static const int kWay[4][2] = { { kW, 0 }, { kW, kD }, { kS, 0 }, { kA, 0 } };
                const int turn = f / 24 % 4;
                if (mouse)
                    Point(640 + (turn == 1 ? 120.0f : turn == 3 ? -120.0f : 0), 410 + (turn == 0 || turn == 1 ? -120.0f : turn == 2 ? 120.0f : 0));
                else
                    for (int k : kWay[turn])
                        if (k && f % 24 < 2)
                            Key(k, true);
                        else if (k && f % 24 > 20)
                            Key(k, false);
                tap(ok, 10, 24);
                break;
            }
            case Context::Timing:
            {
                static const int kWay[4] = { kW, kD, kS, kA };
                if (!mouse)
                    tap(kWay[f / 20 % 4], 5, 20);
                else
                    tap(0x203, 5, 20);
                tap(ok, 12, 20);
                tap(mouse ? 0x202 : 0x1C, 16, 20);
                break;
            }
            default: break;
            }
        }
    }

    bool Active()
    {
        static const bool on = getenv("BAKUGAN_KBM_SCRIPT") != nullptr;
        return on;
    }

    void Run(Context c)
    {
        static const std::vector<Step> steps = Parse(getenv("BAKUGAN_KBM_SCRIPT"));
        static size_t next = 0;
        static int player = 0;
        const double t = Now();
        for (; next < steps.size() && steps[next].when <= t; next++)
        {
            const Step& s = steps[next];
            const bool key = s.what == 'k' || s.what == 'b';
            LOGI("Kbm script: %c%s%g;%g at %.1f s", s.what, key ? (s.sign == '+' ? "+" : "-") : "", s.a, s.b, t);
            switch (s.what)
            {
            case 'k': Key(int(s.a), s.sign == '+'); break;
            case 'b': Key(0x200 + int(s.a), s.sign == '+'); break;
            case 'm': Point(s.a, s.b); break;
            case 'd': Motion(s.a, s.b); break;
            case 'w': Wheel(int(s.a)); break;
            case 'a': player = int(s.a); break;
            }
        }
        if (player)
            Play(c, player == 2);
    }
}
