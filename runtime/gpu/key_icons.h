// Keyboard and mouse in the place of the game's controller buttons: which key or mouse movement does what an Xbox
// button does in each situation (input/kbm.h), and its drawing. Our own art; used by button_icons.cpp.
#pragma once
#include "../input/kbm.h"
#include "icon_canvas.h"
#include "keyboard.h"

namespace rt::gpu::icons
{
    // Buttons found in the game's textures, by what they are on an Xbox pad and how the PlayStation ones are called.
    enum class Glyph : uint8_t
    {
        Cross, Circle, Square, Triangle,     // face: A B X Y
        L1, R1, L2, R2,                      // shoulders / triggers
        Share, Options,                      // BACK / START (caption + button)
        StickL, StickR, StickL3, StickR3,    // analog sticks (move / press)
        DpadUD, DpadLR, DpadR, DpadL, Dpad,  // D-pad with highlighted arms
        Pad,                                 // picture of the whole controller
        PadGlow,                             // same, with a red glow around it (selected)
        Erase,                               // just clear the box (leftovers of a replaced glyph)
        LabelL,                              // bare "LS" caption
        StickBase, StickTop,                 // the battle's moving stick: its socket, and the stick seen at several angles
        SteerGas, SteerArrows, SteerBall,    // the steering panel: RT, the arrows, the Bakugan under them
    };

    struct KeyArt
    {
        enum Kind : uint8_t
        {
            None,        // this button does nothing on the keyboard: the game's drawing stays
            Keys,        // 1 key, 2 side by side, or 4: up, left, down, right
            MouseButton, // `button`: 1 left, 2 right, 3 middle, 4 and 5 the side ones
            MouseMove,   // arrows around it
            MouseShake,  // side to side
            MouseWheel,
            Devices,     // keyboard and mouse side by side
            Clear,
        };
        Kind kind = None;
        uint8_t button = 0, count = 0;
        vestroia::keys::Key key[4] = {};
        bool operator==(const KeyArt&) const = default;
    };

    KeyArt Resolve(Glyph glyph, kbm::Context context, const vestroia::keys::Bindings& keys, bool mouse);
    // Clears the box (`round`: only the disc inside it) and draws.
    void PaintKeyArt(Canvas& c, const Box& box, bool round, bool glow, const KeyArt& art);
}
