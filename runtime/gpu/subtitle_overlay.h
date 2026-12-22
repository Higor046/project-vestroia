// Subtitles of the opening and of the cutscenes, in the look of the game's own speech balloons (subtitle_overlay.cpp).
#pragma once

namespace rt::gpu::subtitle
{
    void Init();              // reads the settings and, in the background, the texts and the game's font
    void SetMode(int size);   // 0 off, 1 small, 2 medium, 3 large
    bool Available();         // there are texts (the menu only shows the option then)
    bool Active();            // something to show now
    void Draw(float x, float y, float w, float h); // over the picture, inside an ImGui frame
}
