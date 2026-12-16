// Project Vestroia - "achievement unlocked" notice over the game: a sphere falls in at the top of the picture, opens
// and unfolds into a bar with the icon, the name and the points; about 5 seconds each, one after the other.
#pragma once
#include <cstdint>

struct ImFont;

namespace vestroia::achievements { class Icons; }

namespace rt::gpu::toast
{
    // Settings and the test variable: BAKUGAN_ACHIEVEMENT_TEST=<seconds>:<id>[,<id>...] shows notices without
    // unlocking anything.
    void Init();
    void SetEnabled(bool on);
    void SetLanguage(int setting); // Settings::achievementLanguage
    void Push(uint32_t id);        // any thread

    // Presenter (with its ImGui lock, inside an ImGui frame).
    bool Active(); // something to draw; cheap
    void Draw(float x, float y, float w, float h, ImFont* body, ImFont* bold); // picture rectangle in ImGui units
    // Icon texture of the presenter's ImGui context, shared with the pause menu (created on the first call).
    const vestroia::achievements::Icons& GameIcons();
}
