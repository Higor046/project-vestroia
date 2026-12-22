// Test aid for keyboard and mouse: plays them without touching the real ones (which are ignored meanwhile).
//   BAKUGAN_KBM_SCRIPT="<seconds>:<command>,...": k+<scan> / k-<scan> key down / up (decimal, common/keyboard.h),
//     b+<n> / b-<n> mouse button, m<x>;<y> pointer in the 1280x720 picture, d<x>;<y> movement, w<n> wheel notches,
//     a1 / a2 / a0 a player that acts by situation with the keyboard / the mouse / stops.
#pragma once
#include "kbm.h"

namespace rt::kbm::test
{
    bool Active();
    void Run(Context c); // once per frame

    // kbm.cpp. `index`: scan code, or 0x200 + mouse button.
    void Key(int index, bool down);
    void Wheel(int notches);
    void Motion(float dx, float dy);
    void Point(float x, float y);
}
