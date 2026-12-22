// Keyboard and mouse: what the game is doing right now, and the mouse where the game has a direct place for it.
//
// The game comes from the Wii and still points at the screen: its input manager (kInput) keeps a position per
// controller in a 1280x720 picture, moved by the left stick here (sub_823AC870, once per frame). While the mouse is in
// use that position is the mouse's. A flag per controller (set by sub_823AD2B0) says whether the pointer is on: the
// battle turns it on to shoot at the rival's Bakugan; the menus and the Gate Card screen never do, although their code to
// pick what is under the pointer is all there, so the flag is set for them only while the mouse is what points.
//
// Aiming a throw is an angle (sub_82257F18): heading and pitch, 16 bits each, with limits. The mouse adds to it.
#include "../common.h"
#include "../input/kbm.h"

#include <algorithm>
#include <atomic>
#include <cmath>

using namespace rt;
using kbm::Context;

extern "C" PPC_FUNC(__imp__sub_823AC870);
extern "C" PPC_FUNC(__imp__sub_823AD2B0);
extern "C" PPC_FUNC(__imp__sub_821E92F8);
extern "C" PPC_FUNC(__imp__sub_82257F18);
extern "C" PPC_FUNC(__imp__sub_822DA208);
extern "C" PPC_FUNC(__imp__sub_822513F8);
extern "C" PPC_FUNC(__imp__sub_8224F598);
extern "C" PPC_FUNC(__imp__sub_8226DF18);
extern "C" PPC_FUNC(__imp__sub_8226E638);
extern "C" PPC_FUNC(__imp__sub_8223C788);
extern "C" PPC_FUNC(__imp__sub_822BD248);
extern "C" PPC_FUNC(__imp__sub_822C8408);
extern "C" PPC_FUNC(__imp__sub_822BF8D0);

namespace
{
    constexpr uint32_t kAppPtr = 0x829CDD04;
    constexpr uint32_t kPointers = 0x829CED20; // -> 24 bytes per player: where it points, and whether it does
    constexpr uint32_t kPosition = 17456; // x, y (floats) per controller
    constexpr uint32_t kPointerOn = 17552; // byte per controller
    constexpr uint32_t kDeviceOf = 17436;  // player -> controller, 32 bits each
    constexpr int kHeadingLimit = 9216, kPitchMin = -4096, kPitchMax = 8160; // as in sub_82257F18

    bool s_gameWants = false; // the game's own value of the flag (player 1)
    bool s_forced = false;

    // Vertical option of controller 0 in the player's profile, as sub_823B67D8 reads it.
    bool PlainY()
    {
        const uint32_t app = r32(kAppPtr), profile = app ? r32(app + 3636) : 0;
        return !profile || r32(profile + 24) != 0;
    }

    void WriteFloat(uint32_t a, float f)
    {
        uint32_t v;
        memcpy(&v, &f, 4);
        w32(a, v);
    }
}

PPC_FUNC(sub_823AC870)
{
    const uint32_t input = ctx.r3.u32;
    kbm::Frame();
    static int last = -1;
    const Context context = kbm::Current();
    if (int(context) != last)
    {
        static const char* const kNames[] = { "menu", "pick", "gate card", "aim", "power", "drive", "intercept", "power battle", "shooting battle", "timing battle" };
        LOGI("Controls: %s", kNames[int(context)]);
        last = int(context);
    }
    const bool point = (context == Context::Menu || context == Context::Pick || context == Context::Gate) && kbm::MouseInUse();
    const uint32_t flag = input + kPointerOn;
    if (point && !s_forced)
        w8(flag, 1);
    else if (!point && s_forced)
        w8(flag, s_gameWants ? 1 : 0);
    s_forced = point;
    __imp__sub_823AC870(ctx, base);
    float x, y;
    if (r8(flag) && kbm::Pointer(x, y))
    {
        if (context == Context::Gate) // this screen's ray through the picture takes both axes the other way round
            x = 1280 - x, y = 720 - y;
        else if (!point && !PlainY()) // the player's "invert" option flips the marker and the shot: not for a mouse
            y = 720 - y;
        WriteFloat(input + kPosition, x);
        WriteFloat(input + kPosition + 4, y);
    }
}

// (input, player, on)
PPC_FUNC(sub_823AD2B0)
{
    const uint32_t input = ctx.r3.u32, player = ctx.r4.u32 & 0xFF;
    const bool on = (ctx.r5.u32 & 0xFF) != 0;
    __imp__sub_823AD2B0(ctx, base);
    if (player < 4 && r32(input + kDeviceOf + player * 4) == 0)
    {
        s_gameWants = on;
        if (s_forced)
            w8(input + kPointerOn, 1);
    }
}

// The game's own marker ("P1") under the pointer. In the menus the Windows cursor is already there, without its delay.
PPC_FUNC(sub_821E92F8)
{
    const uint32_t pointers = r32(kPointers), player = r8(ctx.r3.u32 + 224);
    if (!s_forced || !pointers || player != 0)
        return __imp__sub_821E92F8(ctx, base);
    const uint32_t valid = pointers + player * 24 + 19;
    const uint8_t before = r8(valid);
    w8(valid, 0);
    __imp__sub_821E92F8(ctx, base);
    w8(valid, before);
}

// (this, player): aim of the throw; the angles are at *(this + 44)
PPC_FUNC(sub_82257F18)
{
    const uint32_t self = ctx.r3.u32, player = ctx.r4.u32 & 0xFF;
    if (player == 0)
    {
        kbm::Mark(Context::Aim);
        kbm::SetAimZoom(r8(self + 76) != 0);
        float dx, dy;
        kbm::TakeMotion(dx, dy);
        if ((dx != 0 || dy != 0) && kbm::Current() == Context::Aim)
        {
            const uint32_t angles = r32(self + 44);
            const bool zoom = r8(self + 76) != 0;
            const float k = zoom ? kbm::ZoomFactor() : 1.0f;
            constexpr float kPerCount = 8.0f;
            static float restX = 0, restY = 0; // fractions of slow movements add up
            restX += -dx * kPerCount * k;
            restY += -dy * kPerCount * k;
            const int stepX = int(restX), stepY = int(restY);
            restX -= stepX;
            restY -= stepY;
            w16(angles, uint16_t(int16_t(std::clamp(int16_t(r16(angles)) + stepX, -kHeadingLimit, kHeadingLimit))));
            w16(angles + 2, uint16_t(int16_t(std::clamp(int16_t(r16(angles + 2)) + stepY, kPitchMin, kPitchMax))));
        }
    }
    __imp__sub_82257F18(ctx, base);
}

PPC_FUNC(sub_822DA208) { kbm::MarkTitle(); __imp__sub_822DA208(ctx, base); } // title: any button goes on
PPC_FUNC(sub_822513F8) { kbm::Mark(Context::Pick); __imp__sub_822513F8(ctx, base); }
PPC_FUNC(sub_8224F598) { kbm::Mark(Context::Power); __imp__sub_8224F598(ctx, base); }
PPC_FUNC(sub_8226DF18) { kbm::Mark(Context::Gate); __imp__sub_8226DF18(ctx, base); }
// The tutorial's version: the place is given, only the card is chosen.
PPC_FUNC(sub_8226E638)
{
    kbm::Mark(Context::Gate);
    kbm::MarkCardOnly();
    __imp__sub_8226E638(ctx, base);
}
PPC_FUNC(sub_8223C788)
{
    kbm::Mark(s_gameWants ? Context::Intercept : Context::Drive);
    __imp__sub_8223C788(ctx, base);
}
PPC_FUNC(sub_822BD248) { kbm::Mark(Context::PowerBattle); __imp__sub_822BD248(ctx, base); }
PPC_FUNC(sub_822C8408) { kbm::Mark(Context::Timing); __imp__sub_822C8408(ctx, base); }
PPC_FUNC(sub_822BF8D0) { kbm::Mark(Context::Shooting); __imp__sub_822BF8D0(ctx, base); }
