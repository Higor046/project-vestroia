// Project Vestroia in-game menu (see pause_menu.h). UI only; the presenter owns D3D12 / ImGui.
#include "pause_menu.h"
#include "achievement_toast.h"
#include "subtitle_overlay.h"
#include "achievement_ui.h"
#include "button_icons.h"
#include "../kernel/game_achievements.h"
#include "../common.h"
#include "../input/kbm.h"
#include "gamepad.h"
#include "input_ui.h"
#include "pad_glyphs.h"
#include "vestroia.h"
#include "hd_textures.h"

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace rt
{
    void LogFlush();
    void HostAudioSetVolume(int percent);
    void HostAudioSetFollowVideo(bool on);
    void HostAudioSetPaused(bool paused);
}

namespace rt::gpu::detail
{
    void PresenterSetVsync(bool on);
    void PresenterSetScaler(int scaler, int sharpness);
    void RendererSetAnisotropy(int level);
    void RendererSetAntiAliasing(int mode);
    void RendererSetRenderScale(int percent);
    void RendererSetFpsTarget(int fps);
    void PresenterSetFpsCounter(bool on);
    void PresenterSetFullscreen(bool on);
    bool PresenterFullscreen();
    HWND PresenterWindow();
}

namespace rt::gpu::menu
{
    namespace
    {
        using vestroia::T;
        namespace pad = vestroia::pad;
        namespace glyph = vestroia::glyph;

        std::atomic<bool> s_open{ false }, s_toggle{ false }, s_releaseWait{ false };
        std::atomic<uint64_t> s_closedAt{ 0 };
        enum class Page { Main, Graphics, Options, Keyboard, Keys, Achievements, Quit };
        Page s_page = Page::Main;
        bool s_focusFirst = true;
        bool s_colorsDirty = false; // ApplyColors at the start of the next menu frame
        vestroia::Settings s_settings;
        std::string s_status;
        uint64_t s_statusAt = 0;
        ImFont* s_body = nullptr;
        ImFont* s_bold = nullptr;
        pad::State s_prev;
        bool s_padBack = false, s_padClose = false;
        vestroia::achievements::Unlocked s_unlocked; // copy taken when the menu opens
        int s_filter = 0;
        namespace keys = vestroia::keys;
        keys::Options s_input;
        keys::Bindings s_keys;
        vestroia::inputui::KeyList s_keyList;

        const ImVec4 kRed(0.843f, 0.098f, 0.125f, 1.0f);
        // Light / dark option (ApplyColors).
        ImVec4 kInk, kMuted, kOk, kRedText;

        void SetPage(Page p)
        {
            s_page = p;
            s_focusFirst = true;
        }

        void FocusFirst()
        {
            if (s_focusFirst)
            {
                ImGui::SetKeyboardFocusHere();
                s_focusFirst = false;
            }
        }

        bool BigButton(const char* label, bool primary = false)
        {
            float w = ImGui::GetContentRegionAvail().x;
            if (primary)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, kRed);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.925f, 0.200f, 0.220f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.650f, 0.060f, 0.090f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
            }
            bool pressed = ImGui::Button(label, ImVec2(w, ImGui::GetFrameHeight() * 1.45f));
            if (primary)
                ImGui::PopStyleColor(4);
            return pressed;
        }

        void Status(const std::string& text)
        {
            s_status = text;
            s_statusAt = GetTickCount64();
        }

        // Every graphics option of s_settings to the renderer / presenter (after a preset).
        void ApplyGraphics()
        {
            detail::PresenterSetScaler(s_settings.upscaler, s_settings.sharpness);
            detail::RendererSetAntiAliasing(s_settings.aa);
            detail::RendererSetAnisotropy(s_settings.anisotropy);
            detail::RendererSetRenderScale(s_settings.renderScale);
        }

        void ApplyColors()
        {
            bool dark = vestroia::DarkTheme(s_settings.theme);
            auto pick = [dark](ImVec4 light, ImVec4 night) { return dark ? night : light; };
            kInk = pick(ImVec4(0.08f, 0.08f, 0.09f, 1), ImVec4(0.95f, 0.945f, 0.96f, 1));
            kMuted = pick(ImVec4(0.42f, 0.42f, 0.45f, 1), ImVec4(0.65f, 0.635f, 0.685f, 1));
            kOk = pick(ImVec4(0.10f, 0.55f, 0.25f, 1), ImVec4(0.33f, 0.815f, 0.525f, 1));
            kRedText = pick(kRed, ImVec4(1.0f, 0.49f, 0.49f, 1));
            ImGuiStyle& s = ImGui::GetStyle();
            if (dark)
                ImGui::StyleColorsDark(&s);
            else
                ImGui::StyleColorsLight(&s);
            const ImVec4 hover = pick(ImVec4(1.0f, 0.86f, 0.86f, 1), ImVec4(0.36f, 0.16f, 0.185f, 1));
            const ImVec4 press = pick(ImVec4(1.0f, 0.78f, 0.78f, 1), ImVec4(0.46f, 0.15f, 0.18f, 1));
            ImVec4* c = s.Colors;
            c[ImGuiCol_WindowBg] = pick(ImVec4(1, 1, 1, 0.97f), ImVec4(0.102f, 0.098f, 0.122f, 0.965f));
            c[ImGuiCol_Text] = kInk;
            c[ImGuiCol_TextDisabled] = kMuted;
            c[ImGuiCol_Button] = pick(ImVec4(0.92f, 0.92f, 0.94f, 1), ImVec4(0.188f, 0.180f, 0.224f, 1));
            c[ImGuiCol_ButtonHovered] = hover;
            c[ImGuiCol_ButtonActive] = press;
            c[ImGuiCol_FrameBg] = pick(ImVec4(0.895f, 0.895f, 0.92f, 1), ImVec4(0.165f, 0.157f, 0.196f, 1));
            c[ImGuiCol_FrameBgHovered] = pick(ImVec4(1.0f, 0.93f, 0.93f, 1), ImVec4(0.235f, 0.160f, 0.190f, 1));
            c[ImGuiCol_FrameBgActive] = pick(ImVec4(1.0f, 0.88f, 0.88f, 1), ImVec4(0.30f, 0.17f, 0.20f, 1));
            c[ImGuiCol_CheckboxSelectedBg] = c[ImGuiCol_FrameBg];
            c[ImGuiCol_CheckMark] = kRedText;
            c[ImGuiCol_SliderGrab] = kRed;
            c[ImGuiCol_SliderGrabActive] = ImVec4(0.650f, 0.060f, 0.090f, 1.0f);
            c[ImGuiCol_Header] = pick(ImVec4(1.0f, 0.90f, 0.90f, 1), ImVec4(0.30f, 0.15f, 0.175f, 1));
            c[ImGuiCol_HeaderHovered] = pick(ImVec4(1.0f, 0.84f, 0.84f, 1), hover);
            c[ImGuiCol_HeaderActive] = press;
            c[ImGuiCol_NavCursor] = kRedText;
            c[ImGuiCol_PopupBg] = pick(ImVec4(1, 1, 1, 1), ImVec4(0.150f, 0.143f, 0.180f, 1));
        }

        void Save()
        {
            vestroia::SaveSettings(s_settings);
            icons::ReloadSettings();
        }

        // Keyboard and mouse: saved and in effect at once.
        void SaveInput()
        {
            keys::SaveOptions(s_input);
            keys::Save(s_keys);
            kbm::ReloadSettings();
            pad::SetFirstPlayer(kbm::Separate() ? 1 : 0);
        }

        vestroia::inputui::Style InputStyle(float scale)
        {
            vestroia::inputui::Style st;
            st.ink = kInk, st.muted = kMuted, st.ok = kOk, st.red = kRed;
            st.bold = s_bold;
            st.scale = scale;
            return st;
        }
    }

    bool IsOpen() { return s_open; }

    bool InputBlocked()
    {
        if (s_open)
            return true;
        if (!s_releaseWait)
            return false;
        // After closing, the game gets the pad back once every button is released (the press that
        // closed the menu must not reach the game), or after 1.5 s.
        pad::State st;
        pad::GetMerged(st);
        if (st.buttons == 0 || GetTickCount64() - s_closedAt > 1500)
            s_releaseWait = false;
        return s_releaseWait;
    }

    bool OpenWithin(double ms) { return s_open || double(GetTickCount64() - s_closedAt) < ms; }

    void RequestToggle() { s_toggle = true; }

    bool ShouldOpen()
    {
        bool request = s_toggle.exchange(false);
        static uint16_t prev = 0;
        pad::State st;
        uint16_t buttons = pad::GetMerged(st) ? st.buttons : 0;
        if (detail::PresenterWindow() && GetForegroundWindow() != detail::PresenterWindow())
            buttons = 0;
        bool guide = (buttons & pad::kGuide) && !(prev & pad::kGuide);
        constexpr uint16_t combo = pad::kBack | pad::kStart;
        bool backStart = (buttons & combo) == combo && (prev & combo) != combo;
        prev = buttons;
        return request || guide || backStart;
    }

    int MarkProblem()
    {
        static std::atomic<int> marks{ 0 };
        int n = ++marks;
        LOGW("==== PLAYER MARK #%d: problem reported here", n);
        LogFlush();
        return n;
    }

    void OnOpen()
    {
        s_open = true;
        s_settings = vestroia::LoadSettings();
        s_settings.fullscreen = detail::PresenterFullscreen();
        s_unlocked = achievements::GetUnlocked();
        s_filter = 0;
        s_input = keys::LoadOptions();
        s_keys = keys::Load();
        s_keyList.Cancel();
        s_colorsDirty = true; // the theme option may have changed
        SetPage(Page::Main);
        s_status.clear();
        HostAudioSetPaused(true);
        LOGI("Menu: opened (game paused)");
        LogFlush();
    }

    void OnClose()
    {
        s_keyList.Cancel();
        s_open = false;
        s_closedAt = GetTickCount64();
        s_releaseWait = true;
        HostAudioSetPaused(false);
        LOGI("Menu: closed (game resumed)");
    }

    ImFont* BodyFont() { return s_body; }
    ImFont* BoldFont() { return s_bold; }

    void Setup()
    {
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NoMouseCursorChange;
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        wchar_t windows[MAX_PATH];
        GetWindowsDirectoryW(windows, MAX_PATH);
        std::filesystem::path fonts = std::filesystem::path(windows) / "Fonts";
        std::error_code ec;
        if (std::filesystem::exists(fonts / "segoeui.ttf", ec))
            s_body = io.Fonts->AddFontFromFileTTF(vestroia::Narrow((fonts / "segoeui.ttf").wstring()).c_str(), 22.0f);
        for (const char* bold : { "seguibl.ttf", "segoeuib.ttf" })
            if (!s_bold && std::filesystem::exists(fonts / bold, ec))
                s_bold = io.Fonts->AddFontFromFileTTF(vestroia::Narrow((fonts / bold).wstring()).c_str(), 22.0f);
        if (!s_body)
            s_body = io.Fonts->AddFontDefault();
        if (!s_bold)
            s_bold = s_body;
        ImGuiStyle& s = ImGui::GetStyle();
        s.WindowRounding = 14;
        s.FrameRounding = 9;
        s.GrabRounding = 9;
        s.WindowBorderSize = 0;
        s.FramePadding = ImVec2(14, 9);
        s.ItemSpacing = ImVec2(10, 12);
        s.ItemInnerSpacing = ImVec2(10, 6);
        s.WindowPadding = ImVec2(30, 26);
        ApplyColors();
    }

    void FeedGamepad()
    {
        ImGuiIO& io = ImGui::GetIO();
        pad::State s;
        pad::GetMerged(s);
        if (detail::PresenterWindow() && GetForegroundWindow() != detail::PresenterWindow())
            s = pad::State{};
        auto key = [&](ImGuiKey k, uint16_t bit) {
            bool now = (s.buttons & bit) != 0, was = (s_prev.buttons & bit) != 0;
            if (now != was)
                io.AddKeyEvent(k, now);
        };
        key(ImGuiKey_GamepadFaceDown, pad::kA);
        key(ImGuiKey_GamepadFaceRight, pad::kB);
        key(ImGuiKey_GamepadFaceLeft, pad::kX);
        key(ImGuiKey_GamepadFaceUp, pad::kY);
        key(ImGuiKey_GamepadDpadUp, pad::kDpadUp);
        key(ImGuiKey_GamepadDpadDown, pad::kDpadDown);
        key(ImGuiKey_GamepadDpadLeft, pad::kDpadLeft);
        key(ImGuiKey_GamepadDpadRight, pad::kDpadRight);
        key(ImGuiKey_GamepadL1, pad::kLeftShoulder);
        key(ImGuiKey_GamepadR1, pad::kRightShoulder);
        auto analog = [&](ImGuiKey k, float v) {
            v = std::clamp((v - 0.3f) / 0.6f, 0.0f, 1.0f);
            io.AddKeyAnalogEvent(k, v > 0.1f, v);
        };
        analog(ImGuiKey_GamepadLStickLeft, -s.lx / 32767.0f);
        analog(ImGuiKey_GamepadLStickRight, s.lx / 32767.0f);
        analog(ImGuiKey_GamepadLStickUp, s.ly / 32767.0f);
        analog(ImGuiKey_GamepadLStickDown, -s.ly / 32767.0f);
        s_padBack = (s.buttons & pad::kB) && !(s_prev.buttons & pad::kB);
        s_padClose = ((s.buttons & pad::kStart) && !(s_prev.buttons & pad::kStart)) || ((s.buttons & pad::kGuide) && !(s_prev.buttons & pad::kGuide));
        s_prev = s;
    }

    bool Frame()
    {
        ImGuiIO& io = ImGui::GetIO();
        float scale = std::max(0.6f, io.DisplaySize.y / 720.0f);
        ImGui::GetStyle().FontScaleMain = scale;
        if (std::exchange(s_colorsDirty, false))
            ApplyColors();
        bool keep = true;
        if (s_toggle.exchange(false) || s_padClose)
            keep = false;

        // Dim the frozen game picture.
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 150));

        float width = std::min(io.DisplaySize.x * 0.9f, (s_page == Page::Keyboard || s_page == Page::Keys ? 720.0f : 600.0f) * scale);
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(width, 0));
        ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0), ImVec2(width, io.DisplaySize.y * 0.96f)); // taller pages scroll (focus follows)
        ImGui::Begin("##vestroia_menu", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                                ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::PushFont(s_bold, 0.0f);
        ImGui::TextColored(kRedText, "PROJECT VESTROIA");
        ImGui::PopFont();
        ImGui::PushFont(s_bold, ImGui::GetStyle().FontSizeBase * 1.45f);
        ImGui::TextUnformatted(s_page == Page::Graphics  ? T("Gráficos", "Graphics")
                               : s_page == Page::Options ? T("Controles e som", "Controls and sound")
                               : s_page == Page::Keyboard ? T("Teclado e mouse", "Keyboard and mouse")
                               : s_page == Page::Keys    ? T("Trocar teclas", "Change keys")
                               : s_page == Page::Achievements ? T("Conquistas", "Achievements")
                               : s_page == Page::Quit    ? T("Sair do jogo?", "Quit the game?")
                                                         : T("Jogo pausado", "Game paused"));
        ImGui::PopFont();
        ImGui::Spacing();

        bool ps = glyph::PlayStation(s_settings.icons);
        const bool back = s_padBack || (!s_keyList.Waiting() && ImGui::IsKeyPressed(ImGuiKey_Backspace, false));
        switch (s_page)
        {
        case Page::Main:
            FocusFirst();
            if (BigButton(T("Continuar", "Resume"), true))
                keep = false;
            if (BigButton(T("Gráficos", "Graphics")))
                SetPage(Page::Graphics);
            if (BigButton(T("Controles e som", "Controls and sound")))
                SetPage(Page::Options);
            if (BigButton(T("Teclado e mouse", "Keyboard and mouse")))
                SetPage(Page::Keyboard);
            if (const auto& catalog = achievements::GetCatalog(); !catalog.items.empty())
            {
                int count = 0;
                vestroia::achievements::UnlockedPoints(catalog, s_unlocked, &count);
                std::string label = std::string(T("Conquistas", "Achievements")) + " (" + std::to_string(count) + T(" de ", " of ") + std::to_string(catalog.items.size()) + ")";
                if (BigButton(label.c_str()))
                    SetPage(Page::Achievements);
            }
            if (BigButton(T("Marcar um problema no log", "Mark a problem in the log")))
            {
                int n = MarkProblem();
                Status(std::string(T("Marcado no log (#", "Marked in the log (#")) + std::to_string(n) +
                       T("). Depois use \"Relatar problema\" no launcher.", "). Then use \"Report a problem\" in the launcher."));
            }
            if (BigButton(T("Sair do jogo", "Quit the game")))
                SetPage(Page::Quit);
            if (back)
                keep = false;
            break;

        case Page::Graphics:
        {
            // The longest page: a little tighter, so it fits a 720p window with the button hints.
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10, 8));
            bool changed = false, custom = false;
            FocusFirst();
            float comboW = ImGui::GetContentRegionAvail().x * 0.55f;
            {
                const char* presetNames[] = { vestroia::GraphicsPresetName(0), vestroia::GraphicsPresetName(1), vestroia::GraphicsPresetName(2),
                                              vestroia::GraphicsPresetName(3), vestroia::GraphicsPresetName(4) };
                int item = std::clamp(s_settings.preset, 0, 4);
                ImGui::SetNextItemWidth(comboW);
                if (ImGui::Combo(T("Qualidade", "Quality"), &item, presetNames, 5))
                {
                    vestroia::ApplyGraphicsPreset(s_settings, item);
                    ApplyGraphics();
                    changed = true;
                }
            }
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::TextWrapped("%s", T("Alto: 1080p interno. Ultra: 1440p (placa de vídeo forte).", "High: 1080p inside. Ultra: 1440p (strong graphics card)."));
            ImGui::PopStyleColor();
            {
                const char* scaleNames[] = { "1x (720p)", "1,5x (1080p)", "2x (1440p)", "3x (4K)", "4x (5K)" };
                const int scalePercents[] = { 100, 150, 200, 300, 400 };
                int item = 0;
                while (item < 4 && scalePercents[item] < s_settings.renderScale)
                    item++;
                ImGui::SetNextItemWidth(comboW);
                if (ImGui::Combo(T("Resolução interna", "Internal resolution"), &item, scaleNames, 5))
                {
                    s_settings.renderScale = scalePercents[item];
                    detail::RendererSetRenderScale(s_settings.renderScale);
                    custom = true;
                }
            }
            {
                const char* aaNames[] = { T("Desligado", "Off"), "FXAA", "SMAA" };
                int item = std::clamp(s_settings.aa, 0, 2);
                ImGui::SetNextItemWidth(comboW);
                if (ImGui::Combo(T("Anti-aliasing (cena 3D)", "Anti-aliasing (3D scene)"), &item, aaNames, 3))
                {
                    s_settings.aa = item;
                    detail::RendererSetAntiAliasing(s_settings.aa);
                    custom = true;
                }
            }
            {
                const char* anisoNames[] = { T("Desligado", "Off"), "2x", "4x", "8x", "16x" };
                const int anisoLevels[] = { 1, 2, 4, 8, 16 };
                int item = 0;
                while (item < 4 && anisoLevels[item] < s_settings.anisotropy)
                    item++;
                ImGui::SetNextItemWidth(comboW);
                if (ImGui::Combo(T("Filtro anisotrópico", "Anisotropic filtering"), &item, anisoNames, 5))
                {
                    s_settings.anisotropy = anisoLevels[item];
                    detail::RendererSetAnisotropy(s_settings.anisotropy);
                    custom = true;
                }
            }
            const char* scalerNames[] = { T("Bilinear (simples)", "Bilinear (plain)"), "AMD FSR 1" };
            ImGui::SetNextItemWidth(comboW);
            if (ImGui::Combo(T("Escala para a tela", "Scaling to the screen"), &s_settings.upscaler, scalerNames, 2))
            {
                detail::PresenterSetScaler(s_settings.upscaler, s_settings.sharpness);
                custom = true;
            }
            if (s_settings.upscaler == 1)
            {
                ImGui::SetNextItemWidth(comboW);
                if (ImGui::SliderInt(T("Nitidez (FSR)", "Sharpness (FSR)"), &s_settings.sharpness, 0, 100, "%d%%"))
                {
                    detail::PresenterSetScaler(s_settings.upscaler, s_settings.sharpness);
                    custom = true;
                }
            }
            {
                // Frame rate: the game runs at 30; 60 and 120 add in-between pictures (120 needs a 120 Hz display
                // with VSync on).
                const char* fpsNames[] = { T("30 (original)", "30 (original)"), T("60 (quadros intermediários)", "60 (in-between frames)"),
                                           T("120 (quadros intermediários)", "120 (in-between frames)") };
                int item = s_settings.fpsTarget >= 120 ? 2 : s_settings.fpsTarget >= 60 ? 1 : 0;
                ImGui::SetNextItemWidth(comboW);
                if (ImGui::Combo(T("Quadros por segundo", "Frames per second"), &item, fpsNames, 3))
                {
                    s_settings.fpsTarget = item == 2 ? 120 : item == 1 ? 60 : 30;
                    detail::RendererSetFpsTarget(s_settings.fpsTarget);
                    changed = true;
                }
                if (ImGui::IsItemHovered() && s_settings.fpsTarget >= 120)
                    ImGui::SetTooltip("%s", T("Com VSync, só o que a tela mostra (tela de 60 Hz: 60 fps).", "With VSync, only what the display shows (60 Hz display: 60 fps)."));
            }
            if (ImGui::Checkbox(T("Contador de FPS (F3)", "FPS counter (F3)"), &s_settings.fpsCounter))
            {
                detail::PresenterSetFpsCounter(s_settings.fpsCounter);
                changed = true;
            }
            if (ImGui::Checkbox(T("Tela cheia (F11)", "Fullscreen (F11)"), &s_settings.fullscreen))
            {
                detail::PresenterSetFullscreen(s_settings.fullscreen);
                changed = true;
            }
            ImGui::SameLine(0, 30 * ImGui::GetStyle().FontScaleMain);
            if (ImGui::Checkbox("VSync", &s_settings.vsync))
            {
                detail::PresenterSetVsync(s_settings.vsync);
                changed = true;
            }
            if (ImGui::Checkbox(T("Cartas em HD", "HD cards"), &s_settings.hdTextures))
            {
                hd::SetEnabled(s_settings.hdTextures);
                changed = true;
            }
            if (custom)
                s_settings.preset = 4; // a single option changed by hand: "Custom"
            if (changed || custom)
                Save();
            if (BigButton(T("Voltar", "Back")) || (back && !ImGui::IsAnyItemActive()))
                SetPage(Page::Main);
            ImGui::PopStyleVar();
            break;
        }

        case Page::Options:
        {
            bool changed = false;
            FocusFirst();
            float comboW = ImGui::GetContentRegionAvail().x * 0.55f;
            const char* iconNames[] = { T("Automático (o que estiver em uso)", "Automatic (what is in use)"), "Xbox", "PlayStation", T("Teclado e mouse", "Keyboard and mouse") };
            ImGui::SetNextItemWidth(comboW);
            if (ImGui::Combo(T("Ícones dos botões", "Button icons"), &s_settings.icons, iconNames, 4))
            {
                changed = true;
                Status(T("Ícones trocados: o jogo já mostra os novos.", "Icons changed: the game shows the new ones now."));
            }
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::TextWrapped("%s", T("Vale na hora, no jogo e neste menu.", "Takes effect at once, in the game and in this menu."));
            ImGui::PopStyleColor();
            if (ImGui::Checkbox(T("Todos os controles = jogador 1", "Every controller = player 1"), &s_settings.mergePads))
            {
                pad::Start(s_settings.mergePads);
                changed = true;
            }
            ImGui::SetNextItemWidth(comboW);
            if (ImGui::SliderInt(T("Volume", "Volume"), &s_settings.volume, 0, 100, "%d%%"))
            {
                HostAudioSetVolume(s_settings.volume);
                changed = true;
            }
            if (ImGui::Checkbox(T("Áudio acompanha o FPS", "Audio follows the frame rate"), &s_settings.followFps))
            {
                HostAudioSetFollowVideo(s_settings.followFps);
                changed = true;
            }
            if (subtitle::Available())
            {
                const char* sizes[] = { T("Desligadas", "Off"), T("Pequenas", "Small"), T("Médias", "Medium"), T("Grandes", "Large") };
                ImGui::SetNextItemWidth(comboW);
                if (ImGui::Combo(T("Legendas da história", "Story subtitles"), &s_settings.subtitles, sizes, 4))
                {
                    subtitle::SetMode(s_settings.subtitles);
                    changed = true;
                }
            }
            if (ImGui::Checkbox(T("Avisar quando ganhar uma conquista", "Show a notice for each achievement"), &s_settings.achievementPopup))
            {
                toast::SetEnabled(s_settings.achievementPopup);
                changed = true;
            }
            ImGui::SetNextItemWidth(comboW);
            if (ImGui::BeginCombo(T("Idioma das conquistas", "Achievement language"), vestroia::achievements::LanguageName(s_settings.achievementLanguage)))
            {
                for (int i = 0; i <= vestroia::achievements::kLanguages; i++)
                    if (ImGui::Selectable(vestroia::achievements::LanguageName(i), i == s_settings.achievementLanguage))
                    {
                        s_settings.achievementLanguage = i;
                        toast::SetLanguage(i);
                        changed = true;
                    }
                ImGui::EndCombo();
            }
            const char* themes[] = { T("Automático (tema do Windows)", "Automatic (Windows theme)"), T("Claro", "Light"), T("Escuro", "Dark") };
            ImGui::SetNextItemWidth(comboW);
            if (ImGui::Combo(T("Tema do menu", "Menu theme"), &s_settings.theme, themes, 3))
                changed = s_colorsDirty = true;
            if (changed)
                Save();
            ImGui::Spacing();
            if (BigButton(T("Voltar", "Back")) || (back && !ImGui::IsAnyItemActive()))
                SetPage(Page::Main);
            break;
        }

        case Page::Keyboard:
        {
            const auto st = InputStyle(scale);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10, 8));
            FocusFirst();
            bool changed = vestroia::inputui::General(s_input, ImGui::GetContentRegionAvail().x * 0.5f, st);
            ImGui::Separator();
            ImGui::TextColored(kMuted, "%s", T("Nos minigames e ao guiar, use:", "In the minigames and when steering, use:"));
            ImGui::BeginDisabled(!s_input.enabled);
            changed |= vestroia::inputui::Games(s_input, s_keys, st);
            ImGui::EndDisabled();
            if (changed)
                SaveInput();
            ImGui::Spacing();
            if (BigButton(T("Trocar teclas", "Change keys")))
                SetPage(Page::Keys);
            if (BigButton(T("Voltar", "Back")) || (back && !ImGui::IsAnyItemActive()))
                SetPage(Page::Main);
            ImGui::PopStyleVar();
            break;
        }

        case Page::Keys:
        {
            const auto st = InputStyle(scale);
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::TextWrapped("%s", T("Escolha uma tecla da lista e aperte a nova (vale botão do mouse). Esc desiste.",
                                       "Pick a key from the list and press the new one (mouse buttons too). Esc gives up."));
            ImGui::PopStyleColor();
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * scale, 12 * scale));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10 * scale);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8, 6));
            ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.86f);
            if (ImGui::BeginChild("##keys", ImVec2(0, 340 * scale), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened))
            {
                FocusFirst();
                if (s_keyList.Draw(s_keys, st))
                    SaveInput();
                if (!s_keyList.Note().empty())
                    Status(s_keyList.Note());
            }
            ImGui::EndChild();
            ImGui::PopFont();
            ImGui::PopStyleVar(3);
            ImGui::PopStyleColor();
            if (BigButton(T("Restaurar padrão", "Restore the defaults")))
            {
                s_keyList.Cancel();
                s_keys = keys::Defaults();
                SaveInput();
                Status(T("Teclas de volta ao padrão.", "Keys back to the defaults."));
            }
            if (BigButton(T("Voltar", "Back")) || back)
            {
                s_keyList.Cancel();
                SetPage(Page::Keyboard);
            }
            break;
        }

        case Page::Achievements:
        {
            namespace va = vestroia::achievements;
            const va::Catalog& catalog = achievements::GetCatalog();
            va::UiStyle st;
            st.ink = kInk, st.muted = kMuted, st.ok = kOk, st.red = kRed;
            st.track = ImGui::GetStyleColorVec4(ImGuiCol_Button);
            st.line = ImGui::GetStyleColorVec4(ImGuiCol_Button);
            st.rowHover = ImGui::GetStyleColorVec4(ImGuiCol_FrameBgHovered);
            st.bold = s_bold;
            st.scale = scale;
            st.icon = 50;
            va::DrawSummary(catalog, s_unlocked, st);
            // LB / RB (L1 / R1) change the filter.
            int before = s_filter;
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false))
                s_filter = (s_filter + 2) % 3;
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false))
                s_filter = (s_filter + 1) % 3;
            ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.82f);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kMuted, "%s", ps ? "L1" : "LB");
            ImGui::SameLine(0, 8 * scale);
            va::DrawFilter(s_filter, catalog, s_unlocked, st, 0);
            ImGui::SameLine(0, 8 * scale);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kMuted, "%s", ps ? "R1" : "RB");
            if (s_filter != before)
                s_focusFirst = true;
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10 * scale);
            if (ImGui::BeginChild("##list", ImVec2(0, 330 * scale), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened))
            {
                if (s_focusFirst)
                    ImGui::SetScrollY(0);
                FocusFirst();
                va::DrawList(catalog, s_unlocked, toast::GameIcons(), s_filter, va::ResolveLanguage(s_settings.achievementLanguage), st);
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor();
            ImGui::PopFont();
            if (BigButton(T("Voltar", "Back")) || back)
                SetPage(Page::Main);
            break;
        }

        case Page::Quit:
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::TextWrapped("%s", T("O progresso desde o último salvamento do jogo será perdido.",
                                       "Progress since the game's last save will be lost."));
            ImGui::PopStyleColor();
            FocusFirst();
            if (BigButton(T("Não, voltar", "No, go back"), true) || back)
                SetPage(Page::Main);
            if (BigButton(T("Sim, sair", "Yes, quit")))
            {
                LOGI("Menu: quit by the player");
                LogFlush();
                ExitProcess(0);
            }
            break;
        }

        if (!s_status.empty() && GetTickCount64() - s_statusAt < 6000)
        {
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, kOk);
            ImGui::TextWrapped("%s", s_status.c_str());
            ImGui::PopStyleColor();
        }

        // Button hints.
        ImGui::Spacing();
        ImGui::Separator();
        float r = 11.0f * scale;
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        if (kbm::InUse() || pad::ConnectedCount() == 0)
        {
            const auto hint = [&](const char* key, const char* text) {
                ImVec2 at = ImGui::GetCursorScreenPos();
                const float h = 22 * scale, w = vestroia::inputui::DrawKey(ImGui::GetWindowDrawList(), at, h, key, s_bold);
                ImGui::Dummy(ImVec2(w, h));
                ImGui::SameLine(0, 7 * scale);
                ImGui::TextUnformatted(text);
                ImGui::SameLine(0, 20 * scale);
            };
            hint("Enter", T("Selecionar", "Select"));
            hint("Backspace", T("Voltar", "Back"));
        }
        else
        {
            glyph::Hint(glyph::Button::South, T("Selecionar", "Select"), ps, r, s_bold);
            ImGui::SameLine(0, 22 * scale);
            glyph::Hint(glyph::Button::East, T("Voltar", "Back"), ps, r, s_bold);
            ImGui::SameLine(0, 22 * scale);
            glyph::Hint(glyph::Button::Start, T("Continuar", "Resume"), ps, r, s_bold);
            ImGui::SameLine(0, 22 * scale);
        }
        ImGui::TextUnformatted(T("Esc: fechar", "Esc: close"));
        ImGui::PopStyleColor();
        ImGui::End();
        return keep;
    }
}
