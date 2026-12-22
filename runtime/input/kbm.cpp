// Keyboard and mouse (see kbm.h).
#include "kbm.h"
#include "kbm_test.h"
#include "pointer.h"

#include "../common.h"
#include "../gpu/pause_menu.h"
#include "keyboard.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>

namespace rt::kbm
{
    namespace
    {
        namespace keys = vestroia::keys;
        namespace pad = vestroia::pad;

        constexpr int kButtons = 5;
        constexpr int kInputs = 0x200 + kButtons + 1; // scan codes, then mouse buttons 1..5
        constexpr float kPictureW = 1280.0f, kPictureH = 720.0f;

        int Index(keys::Key k) { return k & keys::kMouse ? 0x200 + (k & 0xF) : k; }

        struct Input
        {
            bool down = false;
            bool pressed = false, released = false; // since the game last read
            bool seen = false;                      // what the game saw last
            bool muted = false;                     // held since before the situation changed: waits for a new press
        };

        std::mutex s_mutex;
        Input s_input[kInputs];
        keys::Bindings s_keys = keys::Defaults();
        keys::Options s_options;
        bool s_loaded = false;
        float s_x = kPictureW / 2, s_y = kPictureH / 2; // pointer in the picture
        float s_motionX = 0, s_motionY = 0;             // since the last TakeMotion
        float s_shakeX = 0, s_shakeY = 0;               // since the last frame
        float s_nudge = 0;                              // recent movement: a bump of the table does not count as use
        ULONGLONG s_nudgeAt = 0, s_rawAt = 0;
        int s_wheel = 0;
        bool s_wheelGap = false;
        std::atomic<ULONGLONG> s_usedAt{ 0 }, s_mouseAt{ 0 }, s_keyAt{ 0 };
        std::atomic<bool> s_enabled{ true }, s_separate{ false };
        std::atomic<bool> s_focus{ true };

        std::atomic<uint32_t> s_frame{ 100 };
        std::atomic<uint32_t> s_cardOnly{ 0 };
        uint32_t s_carryFrom = 0;            // frame the click that chose the Bakugan went on into the strength (0: none)
        constexpr uint32_t kCarryFrames = 8; // about a quarter of a second: shorter is a plain click
        std::atomic<uint32_t> s_marks[int(Context::Count)] = {};
        std::atomic<uint32_t> s_title{ 0 };
        std::atomic<int> s_context{ 0 }, s_battle{ int(Context::Aim) };

        HWND s_hwnd = nullptr;
        bool s_clipped = false;
        constexpr UINT_PTR kTimer = 0x4B4D;

        void LoadLocked()
        {
            s_keys = keys::Load();
            s_options = keys::LoadOptions();
            if (const char* games = test::Active() ? getenv("BAKUGAN_KBM_MOUSE") : nullptr) // e.g. "1011", in the order of keys::Game
                for (int g = 0; g < keys::kGames && games[g]; g++)
                    s_options.mouse[g] = games[g] == '1';
            s_enabled = s_options.enabled;
            s_separate = s_options.separate;
            s_loaded = true;
        }

        void Used(bool mouse)
        {
            const ULONGLONG now = GetTickCount64();
            s_usedAt = now;
            (mouse ? s_mouseAt : s_keyAt) = now;
        }

        void Press(int index, bool down)
        {
            if (index <= 0 || index >= kInputs)
                return;
            Input& i = s_input[index];
            if (i.down == down)
                return;
            i.down = down;
            (down ? i.pressed : i.released) = true;
            if (down)
            {
                i.muted = false;
                Used(index > 0x200);
            }
        }

        void ReleaseAll()
        {
            for (Input& i : s_input)
                i = Input{};
            s_motionX = s_motionY = s_shakeX = s_shakeY = 0;
            s_wheel = 0;
        }

        void Nudge(float dx, float dy)
        {
            const ULONGLONG now = GetTickCount64();
            if (now - s_nudgeAt > 250)
                s_nudge = 0;
            s_nudgeAt = now;
            s_nudge += std::fabs(dx) + std::fabs(dy);
            if (s_nudge > 12)
                Used(true);
        }

        void Move(float dx, float dy)
        {
            s_motionX += dx;
            s_motionY += dy;
            s_shakeX += dx;
            s_shakeY += dy;
            Nudge(dx, dy);
        }

        // The picture inside the window: the largest 16:9 rectangle, centred (gpu/presenter.cpp).
        void PointAt(HWND hwnd, int px, int py)
        {
            RECT r{};
            GetClientRect(hwnd, &r);
            const float w = float(r.right), h = float(r.bottom);
            if (w < 1 || h < 1)
                return;
            const float scale = std::min(w / kPictureW, h / kPictureH);
            // Tablets and remote desktops have no raw movement: there the pointer itself tells that it is in use.
            static int lastX = px, lastY = py;
            if (GetTickCount64() - s_rawAt > 1000)
                Nudge(float(px - lastX), float(py - lastY));
            lastX = px, lastY = py;
            s_x = std::clamp((px - (w - kPictureW * scale) / 2) / scale, 0.0f, kPictureW - 1);
            s_y = std::clamp((py - (h - kPictureH * scale) / 2) / scale, 0.0f, kPictureH - 1);
        }

        bool MouseGameLocked(Context c)
        {
            switch (c)
            {
            case Context::Drive: return s_options.mouse[keys::Driving];
            case Context::PowerBattle: return s_options.mouse[keys::PowerBattle];
            case Context::Shooting: return s_options.mouse[keys::ShootingBattle];
            case Context::Timing: return s_options.mouse[keys::TimingBattle];
            default: return true;
            }
        }

        // ---- one read by the game ----
        bool Read(int index, bool consume)
        {
            Input& i = s_input[index];
            bool now = i.down || i.pressed;
            if (i.seen && i.released && i.pressed) // let go and pressed again between two frames: show the gap first
                now = false;
            if (!consume)
                return now && !i.muted;
            i.seen = now;
            i.pressed = !now && i.pressed; // the new press is still to be shown
            i.released = false;
            if (i.muted && !i.down && !i.pressed)
                i.muted = false;
            return now && !i.muted;
        }

        bool s_held[kInputs]; // this frame
        bool Held(keys::Action a)
        {
            for (keys::Key k : s_keys.key[a])
                if (k && s_held[Index(k)])
                    return true;
            return false;
        }
        // A key of the menus in another situation: not when the player gave that key something to do there.
        bool HeldToo(keys::Action a, keys::Group here)
        {
            for (keys::Key k : s_keys.key[a])
            {
                if (!k || !s_held[Index(k)])
                    continue;
                bool taken = false;
                for (int i = 0; i < keys::kActions; i++)
                    if (keys::GroupOf(keys::Action(i)) == here)
                        taken |= s_keys.key[i][0] == k || s_keys.key[i][1] == k;
                if (!taken)
                    return true;
            }
            return false;
        }
        // Any key that types or moves: not Alt (Alt+Tab), the volume or the media keys.
        bool AnyHeld()
        {
            for (int i = 1; i < kInputs; i++)
            {
                const int code = i & 0xFF;
                if (s_held[i] && (i < 0x100 ? code != 0x38 : i >= 0x200 || code == 0x1C || code == 0x1D || (code >= 0x47 && code <= 0x53)))
                    return true;
            }
            return false;
        }
        bool Mouse(int button) { return s_held[0x200 + button]; }

        void Stick(int16_t& x, int16_t& y, float fx, float fy)
        {
            const float length = std::sqrt(fx * fx + fy * fy);
            if (length > 1)
                fx /= length, fy /= length;
            x = int16_t(std::lround(fx * 32767));
            y = int16_t(std::lround(fy * 32767));
        }
        float Axis(keys::Action minus, keys::Action plus) { return float(Held(plus)) - float(Held(minus)); }

        // Steering: answers at once with half a turn, so that a tap is a slight one, and is all the way in 0.1 s.
        float Ramp(float& value, float target)
        {
            if (target == 0)
                value = std::fabs(value) <= 0.5f ? 0 : value * 0.5f;
            else if (target * value <= 0)
                value = target * 0.5f;
            else
                value = value < target ? std::min(target, value + 0.2f) : std::max(target, value - 0.2f);
            return value;
        }
        float s_steer = 0, s_sharp = 0, s_wheelAngle = 0;

        // Aiming with keys: a tap moves a little, for the exact place; holding picks up speed.
        int s_aimFrames = 0;
        void AimStick(int16_t& x, int16_t& y)
        {
            const float fx = Axis(keys::AimLeft, keys::AimRight), fy = Axis(keys::AimDown, keys::AimUp);
            if (fx == 0 && fy == 0)
                s_aimFrames = 0;
            else
                s_aimFrames++;
            constexpr float kSlow = 0.40f, kFrames = 14; // of the stick's way; about half a second to full speed
            const float length = std::sqrt(fx * fx + fy * fy), k = std::min(1.0f, kSlow + (1 - kSlow) * std::max(0, s_aimFrames - 3) / kFrames);
            if (length > 0)
                Stick(x, y, fx / length * k, fy / length * k);
        }

        // Shaking the mouse: every stretch of movement, in any direction, turns the stick to the other side, as fast as
        // a quick thumb on a real stick (a side lasts two frames) and no faster.
        struct Shake
        {
            float travelled = 0;
            int side = 1, frames = 0;
            int Next(float dx, float dy)
            {
                constexpr float kStep = 20; // counts of movement for one turn of the stick
                frames++;
                travelled += std::fabs(dx) + std::fabs(dy);
                if (travelled >= kStep && frames >= 2)
                {
                    side = -side;
                    frames = 0;
                    travelled = 0;
                }
                return travelled > 0 || frames < 6 ? side : 0; // standing still lets the stick go back
            }
        };
        Shake s_shake[2];

        constexpr float kRingX = 640, kRingY = 410, kRingInside = 40; // Shooting Battle

        pad::State s_pad; // last one built
    }

    void ReloadSettings()
    {
        std::lock_guard lock(s_mutex);
        LoadLocked();
        ReleaseAll();
    }

    bool Enabled()
    {
        if (!s_loaded)
        {
            std::lock_guard lock(s_mutex);
            if (!s_loaded)
                LoadLocked();
        }
        return s_enabled;
    }
    bool Separate() { return Enabled() && s_separate; }
    bool InUse() { return Enabled() && s_usedAt.load() > pad::LastUsedAt(); }
    bool MouseInUse() { return InUse() && s_mouseAt.load() >= s_keyAt.load(); }

    void Frame()
    {
        if (test::Active())
            test::Run(Current());
        const uint32_t frame = ++s_frame;
        // The most specific situation marked in the last two frames.
        int now = 0;
        for (int c = 1; c < int(Context::Count); c++)
            if (s_marks[c].load() && frame - s_marks[c].load() <= (c == int(Context::Power) ? 6u : 2u)) // the strength meter skips a few
                now = c;
        if (now == s_context.load())
            return;
        // Once the strength is picked the game stops asking for it (no Power marks) while the rings close; the throw goes
        // when the button is let go. Until then the situation stays, or the held button would be let go for the game.
        if (s_context.load() == int(Context::Power))
        {
            std::lock_guard lock(s_mutex);
            bool held = s_input[0x200 + 1].down;
            for (keys::Action a : { keys::Power, keys::Ok })
                for (keys::Key k : s_keys.key[a])
                    held |= k && s_input[Index(k)].down;
            if (held)
                return;
        }
        const int before = s_context.exchange(now);
        if (now)
            s_battle = now;
        std::lock_guard lock(s_mutex);
        // A button still held from the last situation must not act in the new one; directions may go on.
        auto mute = [](int index) {
            Input& i = s_input[index];
            if (i.down)
                i.muted = true;
            i.pressed = false;
        };
        for (int b = 1; b <= kButtons; b++)
            mute(0x200 + b);
        for (keys::Action a : { keys::Ok, keys::Back, keys::X, keys::Y, keys::Start, keys::Select, keys::Lock, keys::Zoom, keys::Power, keys::Hit, keys::Hit2 })
            for (keys::Key k : s_keys.key[a])
                if (k)
                    mute(Index(k));
        // Choosing the Bakugan and then holding for strength is one move with the same button: the click that chose it
        // goes on as the strength if it is still held a moment later (a plain click still only chooses).
        s_carryFrom = 0;
        if (before == int(Context::Pick) && now == int(Context::Power))
        {
            s_input[0x200 + 1].muted = false;
            for (keys::Action a : { keys::Power, keys::Ok })
                for (keys::Key k : s_keys.key[a])
                    if (k)
                        s_input[Index(k)].muted = false;
            s_carryFrom = frame;
            LOGI("Controls: the choosing click may go on as the strength");
        }
        s_wheel = 0;
        s_motionX = s_motionY = 0;
        s_steer = s_sharp = s_wheelAngle = 0;
        s_aimFrames = 0;
        s_shake[0] = s_shake[1] = Shake{};
    }

    void Mark(Context c) { s_marks[int(c)] = s_frame.load(); }
    void MarkTitle() { s_title = s_frame.load(); }
    void MarkCardOnly() { s_cardOnly = s_frame.load(); }
    bool OnTitle() { return s_title.load() && s_frame.load() - s_title.load() <= 2; }
    Context Current() { return Context(s_context.load()); }

    bool MouseGame(Context c)
    {
        std::lock_guard lock(s_mutex);
        return MouseGameLocked(c);
    }

    Context LastInBattle() { return Context(s_battle.load()); }
    bool WithMouse(Context c)
    {
        const bool game = c == Context::Drive || c == Context::PowerBattle || c == Context::Shooting || c == Context::Timing;
        return game ? MouseGame(c) : MouseInUse();
    }
    keys::Bindings Keys()
    {
        Enabled(); // loads them
        std::lock_guard lock(s_mutex);
        return s_keys;
    }

    bool Pointer(float& x, float& y)
    {
        if (!MouseInUse())
            return false;
        std::lock_guard lock(s_mutex);
        x = s_x;
        y = s_y;
        return true;
    }

    void TakeMotion(float& dx, float& dy)
    {
        std::lock_guard lock(s_mutex);
        const float k = s_options.sensitivity / 100.0f;
        dx = s_motionX * k;
        dy = s_motionY * k * (s_options.invertY ? -1 : 1);
        s_motionX = s_motionY = 0;
    }

    // The game turns the aim's zoom on and off with each click of the left stick; here the zoom lasts while the button
    // (or key) is held: holding it clicks once, and letting go clicks again if the zoom is still on.
    static std::atomic<bool> s_aimZoom{ false };
    static std::atomic<uint32_t> s_aimZoomFrame{ 0 }; // a value from an earlier aim does not count
    void SetAimZoom(bool on)
    {
        s_aimZoom = on;
        s_aimZoomFrame = s_frame.load();
    }

    float ZoomFactor()
    {
        std::lock_guard lock(s_mutex);
        return s_options.zoomSensitivity / 100.0f;
    }

    void Pad(pad::State& out, bool consume)
    {
        if (!Enabled())
            return;
        std::lock_guard lock(s_mutex);
        if (!consume)
        {
            out = s_pad;
            return;
        }
        pad::State p;
        const float shakeX = std::exchange(s_shakeX, 0.0f), shakeY = std::exchange(s_shakeY, 0.0f);
        for (int i = 1; i < kInputs; i++)
            s_held[i] = Read(i, true);
        const Context context = Current();
        const bool mouse = MouseGameLocked(context);
        auto button = [&](bool on, uint16_t bit) {
            if (on)
                p.buttons |= bit;
        };
        // One notch of the wheel = one press.
        int notch = 0;
        if (s_wheelGap)
            s_wheelGap = false;
        else if (s_wheel)
        {
            notch = s_wheel > 0 ? 1 : -1;
            s_wheel -= notch;
            s_wheelGap = true;
        }

        switch (context)
        {
        case Context::Menu:
        case Context::Pick:
        case Context::Gate:
        {
            const bool stick = context != Context::Menu;
            if (stick)
                Stick(p.lx, p.ly, Axis(keys::Left, keys::Right), Axis(keys::Down, keys::Up));
            else
            {
                button(Held(keys::Up) || notch > 0, pad::kDpadUp);
                button(Held(keys::Down) || notch < 0, pad::kDpadDown);
                button(Held(keys::Left), pad::kDpadLeft);
                button(Held(keys::Right), pad::kDpadRight);
            }
            // Gate Card: the card on the left changes with LB / RB. A click on its arrows, or on the card (next one), does
            // that; where the place is already given, the left and right keys do it too.
            int cardStep = 0;
            if (context == Context::Gate)
            {
                if (Mouse(1) && MouseInUse())
                {
                    if (s_x >= 60 && s_x < 150 && s_y >= 360 && s_y < 470)
                        cardStep = -1;
                    else if (s_x >= 150 && s_x < 410 && s_y >= 290 && s_y < 540)
                        cardStep = 1;
                }
                if (s_cardOnly.load() && s_frame.load() - s_cardOnly.load() <= 2)
                {
                    if (Held(keys::Left))
                        cardStep = -1;
                    else if (Held(keys::Right))
                        cardStep = 1;
                }
            }
            button(cardStep < 0, pad::kLeftShoulder);
            button(cardStep > 0, pad::kRightShoulder);
            {
                // Choosing the Bakugan takes A when it is let go. Held, the button would never let go, and the strength
                // that comes next is held with the same button: here a press is a short A, and holding goes on as the
                // strength (see Frame).
                static bool was = false;
                static uint32_t until = 0;
                const bool ok = Held(keys::Ok) || Mouse(1);
                if (ok && !was)
                    until = s_frame.load() + 2;
                was = ok;
                const bool onCard = context == Context::Gate && Mouse(1) && MouseInUse() && s_x < 410 && s_y >= 290 && s_y < 540;
                button(context == Context::Pick ? ok && s_frame.load() < until : ok && !onCard, pad::kA);
            }
            button(Held(keys::Back) || Mouse(2), pad::kB);
            button(Held(keys::X), pad::kX);
            button(Held(keys::Y), pad::kY);
            button(Held(keys::LB) || (stick && notch > 0), pad::kLeftShoulder);
            button(Held(keys::RB) || (stick && notch < 0), pad::kRightShoulder);
            button(Held(keys::Start), pad::kStart);
            button(Held(keys::Select), pad::kBack);
            if (OnTitle())
                button(AnyHeld(), pad::kA);
            if (Mouse(3)) // turns what is on show
                Stick(p.rx, p.ry, std::clamp(shakeX / 12, -1.0f, 1.0f), std::clamp(-shakeY / 12, -1.0f, 1.0f));
            break;
        }
        case Context::Aim:
            AimStick(p.lx, p.ly);
            button(Held(keys::Lock) || Mouse(1), pad::kA);
        {
            static uint32_t clickFrom = 0, clickUntil = 0, quietUntil = 0;
            const uint32_t frame = s_frame;
            const bool want = Held(keys::Zoom) || Mouse(2);
            const bool zoomed = s_aimZoom && frame - s_aimZoomFrame <= 2;
            if (!want && zoomed && frame >= quietUntil)
            {
                clickFrom = frame + 1; // one frame up first, so the game sees a new press
                clickUntil = frame + 3;
                quietUntil = frame + 12;
            }
            button(want || (frame >= clickFrom && frame < clickUntil), pad::kLeftThumb);
        }
            button(HeldToo(keys::LB, keys::Group::Throw) || notch > 0, pad::kLeftShoulder);
            button(HeldToo(keys::RB, keys::Group::Throw) || notch < 0, pad::kRightShoulder);
            button(HeldToo(keys::Back, keys::Group::Throw), pad::kB);
            button(HeldToo(keys::Start, keys::Group::Throw), pad::kStart);
            button(HeldToo(keys::X, keys::Group::Throw), pad::kX);
            button(HeldToo(keys::Y, keys::Group::Throw) || Mouse(3), pad::kY); // "Y Gate Card" while aiming
            break;
        case Context::Power:
        {
            const bool held = Held(keys::Power) || HeldToo(keys::Ok, keys::Group::Throw) || Mouse(1);
            if (s_carryFrom && (!held || s_frame.load() - s_carryFrom >= kCarryFrames))
            {
                LOGI("Controls: strength %s (mouse %d, keys %d/%d)", held ? "goes on from the held click" : "waits for a new press", int(Mouse(1)),
                    int(Held(keys::Power)), int(Held(keys::Ok)));
                s_carryFrom = 0; // held long enough, or let go: that was only the click that chose
            }
            p.rt = held && !s_carryFrom ? 255 : 0;
        }
            button(HeldToo(keys::Back, keys::Group::Throw) || Mouse(2), pad::kB);
            button(HeldToo(keys::Start, keys::Group::Throw), pad::kStart);
            break;
        case Context::Intercept:
            AimStick(p.lx, p.ly);
            p.rt = Held(keys::Power) || Mouse(1) ? 255 : 0;
            button(HeldToo(keys::Back, keys::Group::Throw) || Mouse(2), pad::kB);
            button(HeldToo(keys::Start, keys::Group::Throw), pad::kStart);
            break;
        case Context::Drive:
        {
            // The keys always steer; the mouse too, if that is the player's choice.
            const float steer = Ramp(s_steer, Axis(keys::SteerLeft, keys::SteerRight)), sharp = Ramp(s_sharp, Axis(keys::SharpLeft, keys::SharpRight));
            p.rt = Held(keys::Gas) || (mouse && Mouse(1)) ? 255 : 0;
            p.lt = Held(keys::Brake) || (mouse && Mouse(2)) ? 255 : 0;
            if (mouse) // the hand sets the angle of the wheel; it comes back slowly by itself
                s_wheelAngle = std::clamp(s_wheelAngle * 0.90f + shakeX * s_options.sensitivity / 100.0f / 90.0f, -1.0f, 1.0f);
            if (sharp != 0)
                Stick(p.rx, p.ry, sharp, 0);
            Stick(p.lx, p.ly, steer != 0 ? steer : sharp != 0 ? sharp : s_wheelAngle, 0);
            button(HeldToo(keys::Start, keys::Group::Drive), pad::kStart);
            break;
        }
        case Context::PowerBattle:
            if (mouse)
            {
                Stick(p.lx, p.ly, float(s_shake[0].Next(shakeX, shakeY)), 0);
                p.rx = p.lx, p.ry = p.ly;
                break;
            }
            Stick(p.lx, p.ly, Axis(keys::LLeft, keys::LRight), Axis(keys::LDown, keys::LUp));
            Stick(p.rx, p.ry, Axis(keys::RLeft, keys::RRight), Axis(keys::RDown, keys::RUp));
            break;
        case Context::Timing:
            if (mouse)
            {
                // Three lanes, three buttons. The stick's lane takes any direction.
                Stick(p.lx, p.ly, 0, Mouse(3) ? 1.0f : 0.0f);
                button(Mouse(1), pad::kX);
                button(Mouse(2), pad::kA);
                break;
            }
            Stick(p.lx, p.ly, Axis(keys::LLeft, keys::LRight), Axis(keys::LDown, keys::LUp));
            Stick(p.rx, p.ry, Axis(keys::RLeft, keys::RRight), Axis(keys::RDown, keys::RUp));
            button(Held(keys::Hit), pad::kA);
            button(Held(keys::Hit2), pad::kX);
            break;
        case Context::Shooting:
            if (mouse)
            {
                // Eight symbols around the middle of the picture: the one the mouse points at.
                const float dx = s_x - kRingX, dy = kRingY - s_y;
                if (const float length = std::sqrt(dx * dx + dy * dy); length > kRingInside)
                    Stick(p.lx, p.ly, dx / length, dy / length);
                p.rt = Mouse(1) ? 255 : 0;
                break;
            }
            Stick(p.lx, p.ly, Axis(keys::LLeft, keys::LRight), Axis(keys::LDown, keys::LUp));
            p.rt = Held(keys::Hit) ? 255 : 0;
            break;
        default: break;
        }
        if (context == Context::PowerBattle || context == Context::Timing || context == Context::Shooting)
            button(HeldToo(keys::Start, keys::Group::Games), pad::kStart);
        if (gpu::menu::InputBlocked() || !s_focus)
            p = pad::State{};
        s_pad = p;
        out = p;
    }

    namespace test
    {
        void Key(int index, bool down) { std::lock_guard lock(s_mutex); Press(index, down); }
        void Wheel(int notches) { std::lock_guard lock(s_mutex); s_wheel += notches; Used(true); }
        void Motion(float dx, float dy) { std::lock_guard lock(s_mutex); Move(dx, dy); }
        void Point(float x, float y)
        {
            std::lock_guard lock(s_mutex);
            s_x = x, s_y = y;
            Used(true);
        }
    }

    // ---- window ----
    namespace
    {
        bool PointerContext(Context c)
        {
            return c == Context::Menu || c == Context::Pick || c == Context::Gate || (c == Context::Shooting && MouseGame(c));
        }

        void Unclip()
        {
            if (s_clipped)
                ClipCursor(nullptr);
            s_clipped = false;
        }

        bool ShowPointer()
        {
            return gpu::menu::IsOpen() || (PointerContext(Current()) && MouseInUse());
        }

        void SetPointer(HWND hwnd)
        {
            RECT r{};
            GetClientRect(hwnd, &r);
            SetCursor(ShowPointer() ? PointerCursor(std::min(int(r.bottom), int(r.right * 9 / 16))) : nullptr);
        }

        // Aiming with the mouse: it must not leave the window.
        void UpdateClip(HWND hwnd)
        {
            const bool keep = Enabled() && GetForegroundWindow() == hwnd && !gpu::menu::IsOpen() && MouseInUse() && !PointerContext(Current()) &&
                              MouseGame(Current());
            if (!keep)
                return Unclip();
            RECT r{};
            GetClientRect(hwnd, &r);
            MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&r), 2);
            ClipCursor(&r);
            s_clipped = true;
        }

        void UpdateShape(HWND hwnd)
        {
            POINT at{};
            GetCursorPos(&at);
            if (WindowFromPoint(at) != hwnd || SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(at.x, at.y)) != HTCLIENT)
                return;
            SetPointer(hwnd);
        }
    }

    void AttachWindow(HWND hwnd)
    {
        s_hwnd = hwnd;
        RAWINPUTDEVICE mouse{ 1, 2, 0, hwnd };
        if (!RegisterRawInputDevices(&mouse, 1, sizeof(mouse)))
            LOGW("Keyboard and mouse: no raw mouse input (error %lu)", GetLastError());
        SetTimer(hwnd, kTimer, 100, nullptr);
        LOGI("Keyboard and mouse: %s", Enabled() ? "on" : "off");
    }

    bool WindowMessage(HWND hwnd, unsigned msg, uint64_t wp, int64_t lp, int64_t& result)
    {
        if (!Enabled() || test::Active())
            return false;
        result = 0;
        static bool released = false; // our own menu has the keys while it is open: the game's are let go, once
        if (!gpu::menu::IsOpen())
            released = false;
        else
        {
            if (!std::exchange(released, true))
            {
                std::lock_guard lock(s_mutex);
                ReleaseAll();
            }
            if (msg != WM_KILLFOCUS && msg != WM_SETFOCUS && msg != WM_TIMER && msg != WM_SETCURSOR)
                return false;
        }
        switch (msg)
        {
        case WM_KILLFOCUS:
        {
            Unclip();
            s_focus = false;
            std::lock_guard lock(s_mutex);
            ReleaseAll();
            return false;
        }
        case WM_SETFOCUS: s_focus = true; return false;
        case WM_MOUSEACTIVATE:
            // The click that brings the window to the front is not a click in the game.
            if (GetForegroundWindow() != hwnd && LOWORD(lp) == HTCLIENT)
            {
                result = MA_ACTIVATEANDEAT;
                return true;
            }
            return false;
        case WM_TIMER:
            if (wp != kTimer)
                return false;
            UpdateClip(hwnd);
            UpdateShape(hwnd);
            return true;
        case WM_SETCURSOR:
            if (LOWORD(lp) != HTCLIENT)
                return false;
            SetPointer(hwnd);
            result = TRUE;
            return true;
        case WM_INPUT:
        {
            RAWINPUT raw;
            UINT size = sizeof(raw);
            if (GetRawInputData(HRAWINPUT(lp), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == UINT(-1) || raw.header.dwType != RIM_TYPEMOUSE)
                return false;
            if (!(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) && (raw.data.mouse.lLastX || raw.data.mouse.lLastY))
            {
                std::lock_guard lock(s_mutex);
                s_rawAt = GetTickCount64();
                Move(float(raw.data.mouse.lLastX), float(raw.data.mouse.lLastY));
            }
            return false; // Windows wants to see it too
        }
        case WM_MOUSEMOVE:
        {
            std::lock_guard lock(s_mutex);
            PointAt(hwnd, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return false;
        }
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
        {
            const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
            const keys::Key key = keys::Key(((lp >> 16) & 0xFF) | (lp & (1 << 24) ? keys::kExtended : 0));
            if ((down && (lp & (1 << 30))) || !keys::Allowed(key) || (down && (msg == WM_SYSKEYDOWN && wp == VK_RETURN)))
                return false;
            std::lock_guard lock(s_mutex);
            Press(Index(key), down);
            return false;
        }
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: case WM_MBUTTONUP:
        case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK: case WM_XBUTTONUP:
        {
            int n = msg <= WM_LBUTTONDBLCLK ? 1 : msg <= WM_RBUTTONDBLCLK ? 2 : msg <= WM_MBUTTONDBLCLK ? 3 : GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 4 : 5;
            const bool down = msg != WM_LBUTTONUP && msg != WM_RBUTTONUP && msg != WM_MBUTTONUP && msg != WM_XBUTTONUP;
            if (down)
                SetCapture(hwnd); // the release arrives even outside the window
            else if (!(wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
                ReleaseCapture();
            std::lock_guard lock(s_mutex);
            PointAt(hwnd, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            Press(0x200 + n, down);
            return true;
        }
        case WM_MOUSEWHEEL:
        {
            static int rest = 0;
            rest += GET_WHEEL_DELTA_WPARAM(wp);
            std::lock_guard lock(s_mutex);
            s_wheel = std::clamp(s_wheel + rest / WHEEL_DELTA, -4, 4);
            rest %= WHEEL_DELTA;
            Used(true);
            return true;
        }
        }
        return false;
    }
}
