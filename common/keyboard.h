// Project Vestroia - keyboard and mouse controls: which key does what (settings.ini [keys]) and the options that
// go with them ([input]). Shared by the launcher, the in-game menu and the runtime (runtime/input/kbm.cpp).
//
// Keys are stored by position (scan code), so W A S D stay together on every keyboard layout; the names shown come
// from the player's own layout.
#pragma once
#include <cstdint>
#include <string>

namespace vestroia::keys
{
    // A key: scan code (+ kExtended for the second set, e.g. the arrows) or a mouse button. 0 = none.
    using Key = uint16_t;
    constexpr Key kExtended = 0x100, kMouse = 0x1000;
    constexpr Key kMouseLeft = kMouse + 1, kMouseRight = kMouse + 2, kMouseMiddle = kMouse + 3, kMouseX1 = kMouse + 4, kMouseX2 = kMouse + 5;

    // Situations: the same key can do something else in each of them.
    enum class Group : int { Menu, Throw, Drive, Games, Count };

    enum Action : int
    {
        // Menus, dialogues, cards
        Up, Down, Left, Right, Ok, Back, X, Y, LB, RB, Start, Select,
        // Throwing
        AimUp, AimDown, AimLeft, AimRight, Lock, Zoom, Power,
        // Steering the Bakugan
        Gas, Brake, SteerLeft, SteerRight, SharpLeft, SharpRight,
        // Minigames: left stick, right stick, the button to hit or shoot (A, RT), the other one (X)
        LUp, LDown, LLeft, LRight, RUp, RDown, RLeft, RRight, Hit, Hit2,
        kActions
    };
    constexpr int kSlots = 2; // keys per action

    struct Bindings { Key key[kActions][kSlots]; };

    const Bindings& Defaults();
    Bindings Load();
    void Save(const Bindings& b); // only what differs from the defaults
    Group GroupOf(Action a);
    const char* ActionName(Action a); // translated
    const char* GroupName(Group g);   // translated
    // "W", "Espaço", "Seta para cima"... as printed on the player's keyboard (UTF-8).
    std::string KeyName(Key k);
    // For a drawing of the key: like KeyName, with a symbol for the arrows.
    std::string KeyCap(Key k);
    // The key or mouse button of a "pressed" window message; 0 for anything else, repeats included.
    Key FromMessage(unsigned msg, uint64_t wp, int64_t lp);
    // Esc and F1..F12 belong to the Project Vestroia menu; the Windows keys to Windows.
    bool Allowed(Key k);
    // Puts `k` in the slot. If another action of the same group had it, that one gets the old key (swap) and is
    // returned; -1 otherwise.
    int Assign(Bindings& b, Action a, int slot, Key k);

    // "Press the new key": the next key or mouse button goes to whoever asked, not to the window. Window thread:
    // CaptureMessage, before anything else looks at the message (true = taken).
    void StartCapture();
    void CancelCapture();
    bool Capturing();
    Key TakeCaptured(); // once; 0 = nothing yet
    bool CaptureMessage(unsigned msg, uint64_t wp, int64_t lp);

    // Minigames, and steering: played with the keyboard or with the mouse ([input] mouse_<name>).
    enum Game : int { PowerBattle, ShootingBattle, TimingBattle, Driving, kGames };
    const char* GameName(Game g); // translated

    struct Options
    {
        bool enabled = true;                                            // [input] keyboard_mouse
        bool mouse[kGames] = { false, true, false, false }; // per minigame: mouse instead of keyboard
        int sensitivity = 100, zoomSensitivity = 60;                    // percent, 10..300
        bool invertY = false;
        bool separate = false;                                          // keyboard = player 1, controllers = players 2 to 4
    };
    Options LoadOptions();
    void SaveOptions(const Options& o);
}
