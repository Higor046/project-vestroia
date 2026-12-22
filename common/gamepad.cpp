// Controllers through SDL3 (see gamepad.h).
#include "gamepad.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#include <windows.h>

namespace vestroia::pad
{
    namespace
    {
        struct Device
        {
            SDL_Gamepad* pad = nullptr;
            SDL_JoystickID id = 0;
            Kind kind = Kind::Other;
            std::string name;
            State state;
            uint16_t rumbleLow = 0, rumbleHigh = 0; // last sent
            uint64_t rumbleSentAt = 0;
        };

        struct Shared
        {
            std::mutex mutex;
            State users[4];
            bool connected[4] = {};
            uint32_t packet[4] = {};
            State merged;
            bool anyConnected = false;
            uint16_t rumble[4][2] = {};
            Kind lastKind = Kind::None;
            uint64_t usedAt = 0;
            int count = 0;
            std::string describe;
        };

        Shared s_shared;
        std::atomic<bool> s_started{ false }, s_stop{ false }, s_merge{ true };
        std::atomic<int> s_first{ 0 };
        std::once_flag s_once;
        std::atomic<void (*)(const char*)> s_log{ nullptr };

        void Log(const std::string& text)
        {
            if (auto log = s_log.load())
                log(text.c_str());
        }

        Kind KindOf(SDL_Gamepad* pad)
        {
            switch (SDL_GetGamepadType(pad))
            {
            case SDL_GAMEPAD_TYPE_XBOX360:
            case SDL_GAMEPAD_TYPE_XBOXONE:
                return Kind::Xbox;
            case SDL_GAMEPAD_TYPE_PS3:
            case SDL_GAMEPAD_TYPE_PS4:
            case SDL_GAMEPAD_TYPE_PS5:
                return Kind::PlayStation;
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
                return Kind::Nintendo;
            default:
                return Kind::Other;
            }
        }

        int16_t FlipY(int16_t v) { return v == -32768 ? int16_t(32767) : int16_t(-v); }
        uint8_t Trigger(int16_t v) { return uint8_t(std::clamp(int(v), 0, 32767) * 255 / 32767); }

        State Read(SDL_Gamepad* pad)
        {
            static constexpr struct { SDL_GamepadButton sdl; uint16_t bit; } kMap[] = {
                { SDL_GAMEPAD_BUTTON_SOUTH, kA }, { SDL_GAMEPAD_BUTTON_EAST, kB },
                { SDL_GAMEPAD_BUTTON_WEST, kX }, { SDL_GAMEPAD_BUTTON_NORTH, kY },
                { SDL_GAMEPAD_BUTTON_BACK, kBack }, { SDL_GAMEPAD_BUTTON_START, kStart },
                { SDL_GAMEPAD_BUTTON_LEFT_STICK, kLeftThumb }, { SDL_GAMEPAD_BUTTON_RIGHT_STICK, kRightThumb },
                { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, kLeftShoulder }, { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, kRightShoulder },
                { SDL_GAMEPAD_BUTTON_DPAD_UP, kDpadUp }, { SDL_GAMEPAD_BUTTON_DPAD_DOWN, kDpadDown },
                { SDL_GAMEPAD_BUTTON_DPAD_LEFT, kDpadLeft }, { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, kDpadRight },
                // PlayStation touchpad click = Back (Share/Create is awkward to reach on DS4/DualSense).
                { SDL_GAMEPAD_BUTTON_TOUCHPAD, kBack },
                { SDL_GAMEPAD_BUTTON_GUIDE, kGuide },
            };
            State s;
            for (const auto& m : kMap)
                if (SDL_GetGamepadButton(pad, m.sdl))
                    s.buttons |= m.bit;
            s.lt = Trigger(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
            s.rt = Trigger(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
            s.lx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
            s.ly = FlipY(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY));
            s.rx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
            s.ry = FlipY(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY));
            return s;
        }

        bool Same(const State& a, const State& b)
        {
            return a.buttons == b.buttons && a.lt == b.lt && a.rt == b.rt && a.lx == b.lx && a.ly == b.ly && a.rx == b.rx && a.ry == b.ry;
        }

        // Deliberate input (not stick noise): a button, a trigger or a stick pushed past half way.
        bool Active(const State& s)
        {
            return s.buttons || s.lt > 64 || s.rt > 64 || std::abs(int(s.lx)) > 16000 || std::abs(int(s.ly)) > 16000 ||
                   std::abs(int(s.rx)) > 16000 || std::abs(int(s.ry)) > 16000;
        }

        // Merge: buttons OR, triggers max, each stick from the pad pushing it furthest.
        void MergeInto(State& into, const State& s)
        {
            into.buttons |= s.buttons;
            into.lt = std::max(into.lt, s.lt);
            into.rt = std::max(into.rt, s.rt);
            auto mag = [](int x, int y) { return x * x + y * y; };
            if (mag(s.lx, s.ly) > mag(into.lx, into.ly))
                into.lx = s.lx, into.ly = s.ly;
            if (mag(s.rx, s.ry) > mag(into.rx, into.ry))
                into.rx = s.rx, into.ry = s.ry;
        }

        std::string DescribeDevices(const std::vector<Device>& devices)
        {
            std::string text;
            for (const Device& d : devices)
            {
                if (!text.empty())
                    text += ", ";
                text += d.name;
                SDL_JoystickConnectionState c = SDL_GetGamepadConnectionState(d.pad);
                if (c == SDL_JOYSTICK_CONNECTION_WIRELESS)
                    text += " (Bluetooth)";
                else if (c == SDL_JOYSTICK_CONNECTION_WIRED)
                    text += " (USB)";
            }
            return text;
        }

        void Thread()
        {
            SetThreadDescription(GetCurrentThread(), L"vestroia gamepad");
            // The game window is not an SDL window: SDL must not drop input as "app in background".
            SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
            SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
            SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
            SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_PLAYER_LED, "1");
            if (!SDL_Init(SDL_INIT_GAMEPAD))
            {
                std::string error = std::string("controllers: SDL init failed: ") + SDL_GetError();
                {
                    std::lock_guard lock(s_shared.mutex);
                    s_shared.describe = error;
                }
                Log(error);
                return;
            }
            HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            std::vector<Device> devices;
            bool changedList = true;
            while (!s_stop)
            {
                SDL_Event e;
                while (SDL_PollEvent(&e))
                {
                    if (e.type == SDL_EVENT_GAMEPAD_ADDED)
                    {
                        if (SDL_Gamepad* pad = SDL_OpenGamepad(e.gdevice.which))
                        {
                            Device d;
                            d.pad = pad;
                            d.id = e.gdevice.which;
                            d.kind = KindOf(pad);
                            const char* name = SDL_GetGamepadName(pad);
                            d.name = name ? name : "Controller";
                            if (d.kind == Kind::PlayStation)
                                SDL_SetGamepadLED(pad, 215, 25, 32); // Project Vestroia red
                            devices.push_back(d);
                            changedList = true;
                        }
                    }
                    else if (e.type == SDL_EVENT_GAMEPAD_REMOVED)
                    {
                        for (size_t i = 0; i < devices.size(); ++i)
                            if (devices[i].id == e.gdevice.which)
                            {
                                SDL_CloseGamepad(devices[i].pad);
                                devices.erase(devices.begin() + i);
                                changedList = true;
                                break;
                            }
                    }
                }

                const bool merge = s_merge;
                const int first = s_first;
                State users[4], merged;
                bool connected[4] = {};
                Kind used = Kind::None;
                for (size_t i = 0; i < devices.size(); ++i)
                {
                    Device& d = devices[i];
                    State s = Read(d.pad);
                    if (Active(s) && !Same(s, d.state))
                        used = d.kind;
                    d.state = s;
                    MergeInto(merged, s);
                    int slot = first + (merge ? 0 : int(i));
                    if (slot < 4)
                    {
                        MergeInto(users[slot], s);
                        connected[slot] = true;
                    }
                }

                uint16_t rumble[4][2];
                {
                    std::lock_guard lock(s_shared.mutex);
                    for (int u = 0; u < 4; ++u)
                    {
                        if (connected[u] != s_shared.connected[u] || !Same(users[u], s_shared.users[u]))
                            s_shared.packet[u]++;
                        s_shared.users[u] = users[u];
                        s_shared.connected[u] = connected[u];
                        rumble[u][0] = s_shared.rumble[u][0];
                        rumble[u][1] = s_shared.rumble[u][1];
                    }
                    s_shared.merged = merged;
                    s_shared.anyConnected = !devices.empty();
                    if (used != Kind::None)
                    {
                        s_shared.lastKind = used;
                        s_shared.usedAt = GetTickCount64();
                    }
                    else if (changedList && s_shared.lastKind == Kind::None && !devices.empty())
                        s_shared.lastKind = devices.front().kind;
                    if (changedList)
                    {
                        s_shared.count = int(devices.size());
                        s_shared.describe = DescribeDevices(devices);
                        if (devices.empty())
                            s_shared.lastKind = Kind::None;
                    }
                }
                if (changedList)
                {
                    std::string text = DescribeDevices(devices);
                    Log("controllers (" + std::to_string(devices.size()) + "): " + (text.empty() ? std::string("none") : text) +
                        (merge ? " - all drive player 1" : " - one player each"));
                }
                changedList = false;

                // Vibration: SDL effects have a duration, XInput's last until changed -> resend
                // every second while a motor is on.
                uint64_t now = SDL_GetTicks();
                for (size_t i = 0; i < devices.size(); ++i)
                {
                    Device& d = devices[i];
                    int slot = first + (merge ? 0 : int(i));
                    uint16_t low = slot < 4 ? rumble[slot][0] : 0, high = slot < 4 ? rumble[slot][1] : 0;
                    bool change = low != d.rumbleLow || high != d.rumbleHigh;
                    if (change || ((low || high) && now - d.rumbleSentAt > 1000))
                    {
                        SDL_RumbleGamepad(d.pad, low, high, (low || high) ? 2000 : 0);
                        d.rumbleLow = low, d.rumbleHigh = high, d.rumbleSentAt = now;
                    }
                }

                if (timer)
                {
                    LARGE_INTEGER due;
                    due.QuadPart = -40000; // 4 ms
                    SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                    WaitForSingleObject(timer, 20);
                }
                else
                    Sleep(4);
            }
            for (Device& d : devices)
            {
                SDL_RumbleGamepad(d.pad, 0, 0, 0);
                SDL_CloseGamepad(d.pad);
            }
            if (timer)
                CloseHandle(timer);
            SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        }
    }

    void Start(bool mergeAll)
    {
        s_merge = mergeAll;
        std::call_once(s_once, [] {
            s_started = true;
            std::thread(Thread).detach(); // detached: a joinable static thread would terminate() at exit
        });
    }

    void Stop()
    {
        // Asks the thread to stop the motors and close the pads; it finishes on its own.
        if (s_started.exchange(false))
            s_stop = true;
    }

    bool Get(int user, State& out, uint32_t* packet)
    {
        if (!s_started)
            Start(s_merge);
        if (user < 0 || user >= 4)
            return false;
        std::lock_guard lock(s_shared.mutex);
        if (!s_shared.connected[user])
            return false;
        out = s_shared.users[user];
        if (packet)
            *packet = s_shared.packet[user];
        return true;
    }

    bool GetMerged(State& out)
    {
        if (!s_started)
            Start(s_merge);
        std::lock_guard lock(s_shared.mutex);
        out = s_shared.merged;
        return s_shared.anyConnected;
    }

    void SetRumble(int user, uint16_t low, uint16_t high)
    {
        if (user < 0 || user >= 4)
            return;
        std::lock_guard lock(s_shared.mutex);
        s_shared.rumble[user][0] = low;
        s_shared.rumble[user][1] = high;
    }

    void SetLogCallback(void (*log)(const char* text)) { s_log = log; }

    Kind LastUsedKind()
    {
        std::lock_guard lock(s_shared.mutex);
        return s_shared.lastKind;
    }

    uint64_t LastUsedAt()
    {
        std::lock_guard lock(s_shared.mutex);
        return s_shared.usedAt;
    }

    void Merge(State& into, const State& s) { MergeInto(into, s); }
    void SetFirstPlayer(int player) { s_first = std::clamp(player, 0, 3); }

    int ConnectedCount()
    {
        std::lock_guard lock(s_shared.mutex);
        return s_shared.count;
    }

    std::string Describe()
    {
        std::lock_guard lock(s_shared.mutex);
        return s_shared.describe;
    }
}
