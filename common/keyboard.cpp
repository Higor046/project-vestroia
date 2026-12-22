// Keyboard and mouse controls (see keyboard.h).
#include "keyboard.h"

#include "vestroia.h"

#include <algorithm>
#include <atomic>
#include <cwchar>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace vestroia::keys
{
    namespace
    {
        constexpr Key kUp = kExtended + 0x48, kDown = kExtended + 0x50, kLeft = kExtended + 0x4B, kRight = kExtended + 0x4D;
        constexpr Key kW = 0x11, kA = 0x1E, kS = 0x1F, kD = 0x20, kQ = 0x10, kE = 0x12, kR = 0x13, kF = 0x21, kC = 0x2E;
        constexpr Key kSpace = 0x39, kEnter = 0x1C, kBackspace = 0x0E, kTab = 0x0F, kShift = 0x2A;

        struct Info { const wchar_t* ini; Group group; const char *pt, *en; Key key[kSlots]; };
        constexpr Info kInfo[kActions] = {
            { L"up", Group::Menu, "Cima", "Up", { kW, kUp } },
            { L"down", Group::Menu, "Baixo", "Down", { kS, kDown } },
            { L"left", Group::Menu, "Esquerda", "Left", { kA, kLeft } },
            { L"right", Group::Menu, "Direita", "Right", { kD, kRight } },
            { L"ok", Group::Menu, "Confirmar", "Confirm", { kEnter, kSpace } },
            { L"back", Group::Menu, "Voltar", "Back", { kBackspace, 0 } },
            { L"x", Group::Menu, "Botão X (aleatório, opções do jogo)", "X button (random, game options)", { kR, 0 } },
            { L"y", Group::Menu, "Botão Y (detalhes, editar deck)", "Y button (details, edit deck)", { kF, 0 } },
            { L"lb", Group::Menu, "Anterior (LB)", "Previous (LB)", { kQ, 0 } },
            { L"rb", Group::Menu, "Próximo (RB)", "Next (RB)", { kE, 0 } },
            { L"start", Group::Menu, "START (informações)", "START (info)", { kTab, 0 } },
            { L"select", Group::Menu, "BACK", "BACK", { kC, 0 } },
            { L"aim_up", Group::Throw, "Mira para cima", "Aim up", { kW, kUp } },
            { L"aim_down", Group::Throw, "Mira para baixo", "Aim down", { kS, kDown } },
            { L"aim_left", Group::Throw, "Mira para a esquerda", "Aim left", { kA, kLeft } },
            { L"aim_right", Group::Throw, "Mira para a direita", "Aim right", { kD, kRight } },
            { L"lock", Group::Throw, "Travar a mira", "Lock the aim", { kSpace, kEnter } },
            { L"zoom", Group::Throw, "Zoom", "Zoom", { kShift, 0 } },
            { L"power", Group::Throw, "Força (segurar e soltar)", "Power (hold and release)", { kSpace, 0 } },
            { L"gas", Group::Drive, "Acelerar", "Accelerate", { kW, kUp } },
            { L"brake", Group::Drive, "Frear", "Brake", { kS, kDown } },
            { L"steer_left", Group::Drive, "Virar à esquerda", "Steer left", { kA, kLeft } },
            { L"steer_right", Group::Drive, "Virar à direita", "Steer right", { kD, kRight } },
            { L"sharp_left", Group::Drive, "Curva fechada à esquerda", "Sharp turn left", { kQ, 0 } },
            { L"sharp_right", Group::Drive, "Curva fechada à direita", "Sharp turn right", { kE, 0 } },
            { L"l_up", Group::Games, "Analógico L: cima", "Left stick: up", { kW, 0 } },
            { L"l_down", Group::Games, "Analógico L: baixo", "Left stick: down", { kS, 0 } },
            { L"l_left", Group::Games, "Analógico L: esquerda", "Left stick: left", { kA, 0 } },
            { L"l_right", Group::Games, "Analógico L: direita", "Left stick: right", { kD, 0 } },
            { L"r_up", Group::Games, "Analógico R: cima", "Right stick: up", { kUp, 0 } },
            { L"r_down", Group::Games, "Analógico R: baixo", "Right stick: down", { kDown, 0 } },
            { L"r_left", Group::Games, "Analógico R: esquerda", "Right stick: left", { kLeft, 0 } },
            { L"r_right", Group::Games, "Analógico R: direita", "Right stick: right", { kRight, 0 } },
            { L"hit", Group::Games, "Botão A / atirar", "A button / shoot", { kSpace, 0 } },
            { L"hit2", Group::Games, "Botão X", "X button", { kEnter, 0 } },
        };
        constexpr const wchar_t* kGameIni[kGames] = { L"mouse_power", L"mouse_shooting", L"mouse_timing", L"mouse_driving" };
    }

    const Bindings& Defaults()
    {
        static const Bindings b = [] {
            Bindings d{};
            for (int a = 0; a < kActions; a++)
                for (int s = 0; s < kSlots; s++)
                    d.key[a][s] = kInfo[a].key[s];
            return d;
        }();
        return b;
    }

    Bindings Load()
    {
        Bindings b = Defaults();
        const std::wstring ini = SettingsPath().wstring();
        for (int a = 0; a < kActions; a++)
        {
            wchar_t text[64] = {};
            if (!GetPrivateProfileStringW(L"keys", kInfo[a].ini, L"", text, 64, ini.c_str()))
                continue;
            const wchar_t* p = text;
            for (int s = 0; s < kSlots; s++)
            {
                wchar_t* end = nullptr;
                unsigned long v = wcstoul(p, &end, 10);
                const bool read = end != p;
                b.key[a][s] = read && v <= 0xFFFF && Allowed(Key(v)) ? Key(v) : Key(0);
                p = read && *end == L',' ? end + 1 : L"";
            }
            if (!b.key[a][0] && !b.key[a][1]) // an action without any key would be a trap: damaged line
                for (int s = 0; s < kSlots; s++)
                    b.key[a][s] = kInfo[a].key[s];
        }
        return b;
    }

    void Save(const Bindings& b)
    {
        const std::wstring ini = SettingsPath().wstring();
        for (int a = 0; a < kActions; a++)
        {
            const bool same = std::equal(b.key[a], b.key[a] + kSlots, kInfo[a].key);
            const std::wstring text = std::to_wstring(b.key[a][0]) + L"," + std::to_wstring(b.key[a][1]);
            WritePrivateProfileStringW(L"keys", kInfo[a].ini, same ? nullptr : text.c_str(), ini.c_str());
        }
    }

    Group GroupOf(Action a) { return kInfo[a].group; }
    const char* ActionName(Action a) { return T(kInfo[a].pt, kInfo[a].en); }

    const char* GroupName(Group g)
    {
        switch (g)
        {
        case Group::Menu: return T("Menus e cartas", "Menus and cards");
        case Group::Throw: return T("Lançamento", "Throwing");
        case Group::Drive: return T("Guiar o Bakugan", "Steering the Bakugan");
        default: return T("Minigames", "Minigames");
        }
    }

    const char* GameName(Game g)
    {
        switch (g)
        {
        case PowerBattle: return "Power Battle";
        case ShootingBattle: return "Shooting Battle";
        case TimingBattle: return "Timing Battle";
        default: return T("Guiar o Bakugan", "Steering the Bakugan");
        }
    }

    std::string KeyName(Key k)
    {
        switch (k)
        {
        case 0: return "-";
        case kMouseLeft: return T("Botão esquerdo", "Left button");
        case kMouseRight: return T("Botão direito", "Right button");
        case kMouseMiddle: return T("Botão do meio", "Middle button");
        case kMouseX1: return T("Mouse 4", "Mouse 4");
        case kMouseX2: return T("Mouse 5", "Mouse 5");
        case kUp: return T("Seta para cima", "Up arrow");
        case kDown: return T("Seta para baixo", "Down arrow");
        case kLeft: return T("Seta para a esquerda", "Left arrow");
        case kRight: return T("Seta para a direita", "Right arrow");
        case kSpace: return T("Espaço", "Space");
        case kEnter: return "Enter";
        case kBackspace: return "Backspace";
        case kTab: return "Tab";
        case kShift: return "Shift";
        }
        wchar_t name[64] = {};
        LONG l = LONG(k & 0xFF) << 16 | (k & kExtended ? 1L << 24 : 0);
        if (!GetKeyNameTextW(l, name, 64))
            return "#" + std::to_string(k);
        return Narrow(name);
    }

    std::string KeyCap(Key k)
    {
        switch (k)
        {
        case kUp: return "\xE2\x86\x91";
        case kDown: return "\xE2\x86\x93";
        case kLeft: return "\xE2\x86\x90";
        case kRight: return "\xE2\x86\x92";
        default: return KeyName(k);
        }
    }

    Key FromMessage(unsigned msg, uint64_t wp, int64_t lp)
    {
        switch (msg)
        {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: return lp & (1 << 30) ? Key(0) : Key(((lp >> 16) & 0xFF) | (lp & (1 << 24) ? kExtended : 0));
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: return kMouseLeft;
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: return kMouseRight;
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: return kMouseMiddle;
        case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK: return GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? kMouseX1 : kMouseX2;
        default: return 0;
        }
    }

    namespace
    {
        std::atomic<bool> s_capturing{ false };
        std::atomic<Key> s_captured{ 0 };
    }
    void StartCapture() { s_captured = 0, s_capturing = true; }
    void CancelCapture() { s_capturing = false; }
    bool Capturing() { return s_capturing; }
    Key TakeCaptured() { return s_captured.exchange(0); }
    bool CaptureMessage(unsigned msg, uint64_t wp, int64_t lp)
    {
        if (!s_capturing)
            return false;
        if (msg == WM_KILLFOCUS)
            s_capturing = false;
        const Key k = FromMessage(msg, wp, lp);
        if (!k)
            return msg == WM_CHAR || msg == WM_SYSCHAR;
        if (k == 0x01) // Esc gives up
            s_capturing = false;
        else if (Allowed(k))
        {
            s_captured = k;
            s_capturing = false;
        }
        return true;
    }

    bool Allowed(Key k)
    {
        if (k >= kMouseLeft && k <= kMouseX2)
            return true;
        if (!k || k > 0x1FF)
            return false;
        const bool function = (k >= 0x3B && k <= 0x44) || k == 0x57 || k == 0x58; // F1..F10, F11, F12
        const bool windows = k == kExtended + 0x5B || k == kExtended + 0x5C || k == kExtended + 0x5D;
        return k != 0x01 && !function && !windows;
    }

    int Assign(Bindings& b, Action a, int slot, Key k)
    {
        const Key old = b.key[a][slot];
        if (old == k)
            return -1;
        int other = -1;
        for (int i = 0; i < kActions && k; i++)
            for (int s = 0; s < kSlots; s++)
                if (kInfo[i].group == kInfo[a].group && b.key[i][s] == k)
                {
                    b.key[i][s] = old;
                    if (i != a)
                        other = i;
                }
        b.key[a][slot] = k;
        return other;
    }

    Options LoadOptions()
    {
        Options o;
        const std::wstring ini = SettingsPath().wstring();
        auto get = [&](const wchar_t* key, int def) { return int(GetPrivateProfileIntW(L"input", key, def, ini.c_str())); };
        o.enabled = get(L"keyboard_mouse", o.enabled) != 0;
        for (int g = 0; g < kGames; g++)
            o.mouse[g] = get(kGameIni[g], o.mouse[g]) != 0;
        o.sensitivity = std::clamp(get(L"mouse_sensitivity", o.sensitivity), 10, 300);
        o.zoomSensitivity = std::clamp(get(L"mouse_zoom_sensitivity", o.zoomSensitivity), 10, 300);
        o.invertY = get(L"mouse_invert_y", o.invertY) != 0;
        o.separate = get(L"keyboard_separate", o.separate) != 0;
        return o;
    }

    void SaveOptions(const Options& o)
    {
        const std::wstring ini = SettingsPath().wstring();
        auto put = [&](const wchar_t* key, int v) { WritePrivateProfileStringW(L"input", key, std::to_wstring(v).c_str(), ini.c_str()); };
        put(L"keyboard_mouse", o.enabled);
        for (int g = 0; g < kGames; g++)
            put(kGameIni[g], o.mouse[g]);
        put(L"mouse_sensitivity", o.sensitivity);
        put(L"mouse_zoom_sensitivity", o.zoomSensitivity);
        put(L"mouse_invert_y", o.invertY);
        put(L"keyboard_separate", o.separate);
    }
}
