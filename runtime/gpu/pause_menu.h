// Project Vestroia in-game menu (pause): opened with Esc / F1, the PS / Xbox button or Back+Start.
// While it is open the presenter keeps showing the last frame with the menu on top (the GPU
// thread loops in the presenter, so the game waits for it), the game gets a neutral controller,
// host audio is silent and the emulated vblank stops.
#pragma once

struct ImFont;

namespace rt::gpu::menu
{
    // Read by the input, vblank and audio code.
    bool IsOpen();
    // Open, or just closed and waiting for the controller buttons to be released.
    bool InputBlocked();
    // Open now or closed less than `ms` ago: stalls this long are the pause, not a problem.
    bool OpenWithin(double ms);

    // Keyboard toggle (window thread).
    void RequestToggle();
    // Called once per presented frame: true when the menu should open now (keyboard request or
    // controller shortcut).
    bool ShouldOpen();

    void OnOpen();
    void OnClose();
    // Builds the ImGui UI for one frame (ImGui::NewFrame already called). False = close.
    bool Frame();
    // Fonts and style (ImGui context current).
    void Setup();
    ImFont* BodyFont(); // after Setup
    ImFont* BoldFont();
    // Feeds the controller to ImGui (before ImGui::NewFrame).
    void FeedGamepad();
    // "==== PLAYER MARK #n" in the log (F12 and the menu item); returns n.
    int MarkProblem();
}
