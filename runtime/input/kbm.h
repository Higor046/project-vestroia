// Keyboard and mouse: read from the game window, turned into what each situation of the game needs.
//  - Keys and buttons become a virtual Xbox pad for player 1 (kernel/xam.cpp), by situation (Context).
//  - The mouse points directly wherever the game has a position or an angle for it (hooks/mouse_aim.cpp).
// Keys and options: common/keyboard.h.
//
// Tests without the real keyboard and mouse: kbm_test.h.
#pragma once
#include <cstdint>

#include "gamepad.h"
#include "keyboard.h"

struct HWND__;

namespace rt::kbm
{
    // What the game is doing, told by the hooks every frame.
    enum class Context : int
    {
        Menu,         // menus, dialogues, everything else
        Pick,         // choosing the Bakugan to throw
        Gate,         // choosing where the Gate Card goes
        Aim,          // aiming the throw
        Power,        // strength of the throw
        Drive,        // steering the own Bakugan
        Intercept,    // shooting at the rival's Bakugan
        PowerBattle,
        Shooting,     // ring of symbols around the middle: direction, then fire
        Timing,       // A, X or the stick in time with the symbols
        Count
    };

    // Window thread. True = the message is done with (`result` is the answer to it).
    bool WindowMessage(HWND__* hwnd, unsigned msg, uint64_t wp, int64_t lp, int64_t& result);
    void AttachWindow(HWND__* hwnd);

    void ReloadSettings();      // settings.ini changed (in-game menu)
    bool Enabled();             // [input] keyboard_mouse
    bool Separate();            // keyboard = player 1, controllers = players 2 to 4
    bool InUse();               // keyboard or mouse used after the controller (button icons)
    bool MouseInUse();          // ... and the mouse is what points

    // Game thread, once per frame. Frame() starts a new one; Mark() says which situation it is in.
    void Frame();
    void Mark(Context c);
    Context Current();
    // Title screen ("press ... to continue"): any key, mouse button or controller button will do.
    void MarkTitle();
    void MarkCardOnly(); // the Gate Card screen where the place is given: only the card is chosen
    bool OnTitle();
    Context LastInBattle(); // the last one that was not a menu
    // Is this minigame (or steering) played with the mouse?
    bool MouseGame(Context c);
    // Icons: is it the mouse that does things there? The player's choice in the minigames, what is in use elsewhere.
    bool WithMouse(Context c);
    vestroia::keys::Bindings Keys();

    // Pointer in the 1280x720 picture; false while the mouse is not what points.
    bool Pointer(float& x, float& y);
    // Movement since the last call, in counts of the mouse scaled by the sensitivity.
    void TakeMotion(float& dx, float& dy);
    float ZoomFactor(); // how much of it counts with the zoom on
    void SetAimZoom(bool on); // the aim's zoom as the game has it right now (hooks/mouse_aim.cpp)

    // Virtual pad of player 1 for this frame. `consume`: the game's own read (short taps wait for it).
    void Pad(vestroia::pad::State& out, bool consume);
}
