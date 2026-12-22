// The title asks for the language at every boot and goes on by itself after 5 seconds with the highlighted one,
// which comes from the console's language (always English here): whoever did not choose in time got English.
// Now the highlighted one is the last the player chose or, the first time, the language of Windows / the launcher.
//
// Language screen = sub_822D79C0 (state at +20; state 5 stores the choice in app+3640). It and the boot code ask
// sub_823B6AE0 for the console's language: 1 English, 2 German, 3 French, 4 Spanish, 5 Italian, 6 Dutch,
// 7 Swedish, which is Brazilian Portuguese here (kernel/translation.h).
//
// "P1'S TURN" is the player's name and then the rest of the sentence, joined by sub_82224730 (out, size, first, second).
// In Portuguese it is "TURNO P1": the only text with that beginning goes before the name.
#include "../common.h"
#include "vestroia.h" // common

#include <atomic>
#include <string>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

using namespace rt;

extern "C" PPC_FUNC(__imp__sub_822D79C0);
extern "C" PPC_FUNC(__imp__sub_823B6AE0);
extern "C" PPC_FUNC(__imp__sub_82224730);

namespace
{
    constexpr uint32_t kAppPtr = 0x829CDD04;
    constexpr int kEnglish = 1, kPortuguese = 7;

    int Saved() { return int(GetPrivateProfileIntW(L"game", L"text_language", 0, vestroia::SettingsPath().c_str())); }

    int Preferred()
    {
        if (int saved = Saved(); saved >= kEnglish && saved <= kPortuguese)
            return saved;
        if (vestroia::Portuguese())
            return kPortuguese;
        switch (PRIMARYLANGID(GetUserDefaultUILanguage()))
        {
        case LANG_GERMAN: return 2;
        case LANG_FRENCH: return 3;
        case LANG_SPANISH: return 4;
        case LANG_ITALIAN: return 5;
        case LANG_DUTCH: return 6;
        default: return kEnglish;
        }
    }
}

namespace rt
{
    // 1-7, the one chosen on the language screen (before it: the one that will be highlighted there).
    static std::atomic<int> s_chosen{ 0 };
    int GameLanguage() { return s_chosen ? int(s_chosen) : Preferred(); }
}

PPC_FUNC(sub_823B6AE0)
{
    __imp__sub_823B6AE0(ctx, base);
    ctx.r3.u64 = uint32_t(Preferred());
}

PPC_FUNC(sub_822D79C0)
{
    const uint32_t screen = ctx.r3.u32;
    const bool choosing = r32(screen + 20) == 5;
    __imp__sub_822D79C0(ctx, base);
    if (!choosing)
        return;
    const int chosen = int(r32(r32(kAppPtr) + 3640));
    LOGI("Game language: %d", chosen);
    s_chosen = chosen;
    if (chosen >= kEnglish && chosen <= kPortuguese && chosen != Saved())
        WritePrivateProfileStringW(L"game", L"text_language", std::to_wstring(chosen).c_str(), vestroia::SettingsPath().c_str());
}

PPC_FUNC(sub_82224730)
{
    constexpr char16_t kTurn[] = u"TURNO ";
    size_t i = 0;
    while (ctx.r6.u32 && kTurn[i] && r16(ctx.r6.u32 + uint32_t(i) * 2) == kTurn[i])
        i++;
    if (!kTurn[i] && ctx.r5.u32)
        std::swap(ctx.r5.u64, ctx.r6.u64);
    __imp__sub_82224730(ctx, base);
}
