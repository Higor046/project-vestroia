// Mouse pointer of the game window: our own drawing, as a Windows cursor (no delay), sized for the window.
#pragma once

struct HICON__;

namespace rt::kbm
{
    HICON__* PointerCursor(int pictureHeight); // height of the game's picture in the window, in pixels
}
