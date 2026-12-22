// Project Vestroia - controllers through SDL3: Xbox (XInput), PlayStation 4 (DualShock 4) and
// PlayStation 5 (DualSense) natively over USB or Bluetooth, Switch and generic pads. States come out
// in the XInput layout the game expects. A background thread polls SDL at ~250 Hz.
//
// Merge mode (default): every connected pad drives player 1, so a PlayStation pad that DS4Windows /
// Steam Input also exposes as a virtual Xbox pad does not send double or conflicting input.
#pragma once
#include <cstdint>
#include <string>

namespace vestroia::pad
{
    // XInput button bits.
    enum : uint16_t
    {
        kDpadUp = 0x0001, kDpadDown = 0x0002, kDpadLeft = 0x0004, kDpadRight = 0x0008,
        kStart = 0x0010, kBack = 0x0020, kLeftThumb = 0x0040, kRightThumb = 0x0080,
        kLeftShoulder = 0x0100, kRightShoulder = 0x0200, kA = 0x1000, kB = 0x2000, kX = 0x4000, kY = 0x8000,
        kGuide = 0x0400, // PS / Xbox button (not passed to the game; opens the Project Vestroia menu)
    };

    struct State
    {
        uint16_t buttons = 0;
        uint8_t lt = 0, rt = 0;              // 0..255
        int16_t lx = 0, ly = 0, rx = 0, ry = 0; // XInput convention: +Y is up
    };

    enum class Kind : int { None = 0, Xbox, PlayStation, Nintendo, Other };

    // Starts the polling thread (once; later calls only change the mode). Safe from any thread.
    void Start(bool mergeAll = true);
    void Stop();

    // Player slot 0..3. False if no controller drives that slot. `packet` changes whenever the
    // state changes (XInput dwPacketNumber semantics).
    bool Get(int user, State& out, uint32_t* packet = nullptr);
    // All controllers merged, whatever the mode (launcher / in-game menus).
    bool GetMerged(State& out);
    // Vibration like XInputSetState (0..65535 per motor); kept until changed.
    void SetRumble(int user, uint16_t low, uint16_t high);

    // Kind of the controller that was used last (for button icons); None if none connected yet.
    Kind LastUsedKind();
    uint64_t LastUsedAt(); // GetTickCount64 of that; 0 = never
    // dst |= src: buttons of both, the stick / trigger pushed furthest.
    void Merge(State& into, const State& s);
    // First player driven by a controller (0; 1 when the keyboard is a player of its own).
    void SetFirstPlayer(int player);
    int ConnectedCount();
    // "DualSense Wireless Controller (Bluetooth), Xbox 360 Controller" - for the log and launcher.
    std::string Describe();
    // Called from the pad thread when controllers connect/disconnect ("controllers: ..."), and on
    // SDL errors. Set it before Start().
    void SetLogCallback(void (*log)(const char* text));
}
