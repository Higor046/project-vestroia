// Project Vestroia in-game menu (see pause_menu.h). UI only; the presenter owns D3D12 / ImGui.
#include "pause_menu.h"
#include "button_icons.h"
#include "../common.h"
#include "gamepad.h"
#include "pad_glyphs.h"
#include "vestroia.h"

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>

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
    void RendererSetFps60(bool on);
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
        enum class Page { Main, Graphics, Options, Quit };
        Page s_page = Page::Main;
        bool s_focusFirst = true;
        vestroia::Settings s_settings;
        std::string s_status;
        uint64_t s_statusAt = 0;
        ImFont* s_body = nullptr;
        ImFont* s_bold = nullptr;
        pad::State s_prev;
        bool s_padBack = false, s_padClose = false;

        const ImVec4 kRed(0.843f, 0.098f, 0.125f, 1.0f);
        const ImVec4 kInk(0.08f, 0.08f, 0.09f, 1.0f);
        const ImVec4 kMuted(0.42f, 0.42f, 0.45f, 1.0f);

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

        void Save()
        {
            vestroia::SaveSettings(s_settings);
            icons::ReloadSettings();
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
        SetPage(Page::Main);
        s_status.clear();
        HostAudioSetPaused(true);
        LOGI("Menu: opened (game paused)");
        LogFlush();
    }

    void OnClose()
    {
        s_open = false;
        s_closedAt = GetTickCount64();
        s_releaseWait = true;
        HostAudioSetPaused(false);
        LOGI("Menu: closed (game resumed)");
    }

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
        ImGui::StyleColorsLight(&s);
        s.WindowRounding = 14;
        s.FrameRounding = 9;
        s.GrabRounding = 9;
        s.WindowBorderSize = 0;
        s.FramePadding = ImVec2(14, 9);
        s.ItemSpacing = ImVec2(10, 12);
        s.WindowPadding = ImVec2(30, 26);
        ImVec4* c = s.Colors;
        c[ImGuiCol_WindowBg] = ImVec4(1, 1, 1, 0.97f);
        c[ImGuiCol_Text] = kInk;
        c[ImGuiCol_Button] = ImVec4(0.92f, 0.92f, 0.94f, 1);
        c[ImGuiCol_ButtonHovered] = ImVec4(1.0f, 0.86f, 0.86f, 1);
        c[ImGuiCol_ButtonActive] = ImVec4(1.0f, 0.78f, 0.78f, 1);
        c[ImGuiCol_FrameBg] = ImVec4(0.95f, 0.95f, 0.96f, 1);
        c[ImGuiCol_FrameBgHovered] = ImVec4(1.0f, 0.93f, 0.93f, 1);
        c[ImGuiCol_FrameBgActive] = ImVec4(1.0f, 0.88f, 0.88f, 1);
        c[ImGuiCol_CheckMark] = kRed;
        c[ImGuiCol_SliderGrab] = kRed;
        c[ImGuiCol_SliderGrabActive] = ImVec4(0.650f, 0.060f, 0.090f, 1.0f);
        c[ImGuiCol_Header] = ImVec4(1.0f, 0.90f, 0.90f, 1);
        c[ImGuiCol_HeaderHovered] = ImVec4(1.0f, 0.84f, 0.84f, 1);
        c[ImGuiCol_NavCursor] = kRed;
        c[ImGuiCol_PopupBg] = ImVec4(1, 1, 1, 1);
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
        bool keep = true;
        if (s_toggle.exchange(false) || s_padClose)
            keep = false;

        // Dim the frozen game picture.
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 150));

        float width = std::min(io.DisplaySize.x * 0.9f, 600.0f * scale);
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(width, 0));
        ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0), ImVec2(width, io.DisplaySize.y * 0.96f)); // taller pages scroll (focus follows)
        ImGui::Begin("##vestroia_menu", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                                ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::PushFont(s_bold, 0.0f);
        ImGui::TextColored(kRed, "PROJECT VESTROIA");
        ImGui::PopFont();
        ImGui::PushFont(s_bold, ImGui::GetStyle().FontSizeBase * 1.45f);
        ImGui::TextUnformatted(s_page == Page::Graphics  ? T("Gráficos", "Graphics")
                               : s_page == Page::Options ? T("Controles e som", "Controls and sound")
                               : s_page == Page::Quit    ? T("Sair do jogo?", "Quit the game?")
                                                         : T("Jogo pausado", "Game paused"));
        ImGui::PopFont();
        ImGui::Spacing();

        bool ps = glyph::PlayStation(s_settings.icons);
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
            if (BigButton(T("Marcar um problema no log", "Mark a problem in the log")))
            {
                int n = MarkProblem();
                Status(std::string(T("Marcado no log (#", "Marked in the log (#")) + std::to_string(n) +
                       T("). Depois use \"Relatar problema\" no launcher.", "). Then use \"Report a problem\" in the launcher."));
            }
            if (BigButton(T("Sair do jogo", "Quit the game")))
                SetPage(Page::Quit);
            if (s_padBack)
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
            if (ImGui::Checkbox(T("60 fps (quadros intermediários)", "60 fps (in-between frames)"), &s_settings.fps60))
            {
                detail::RendererSetFps60(s_settings.fps60);
                changed = true;
            }
            ImGui::SameLine(0, 30 * ImGui::GetStyle().FontScaleMain);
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
            if (custom)
                s_settings.preset = 4; // a single option changed by hand: "Custom"
            if (changed || custom)
                Save();
            if (BigButton(T("Voltar", "Back")) || (s_padBack && !ImGui::IsAnyItemActive()))
                SetPage(Page::Main);
            ImGui::PopStyleVar();
            break;
        }

        case Page::Options:
        {
            bool changed = false;
            FocusFirst();
            float comboW = ImGui::GetContentRegionAvail().x * 0.55f;
            const char* iconNames[] = { T("Automático (controle em uso)", "Automatic (controller in use)"), "Xbox", "PlayStation" };
            ImGui::SetNextItemWidth(comboW);
            if (ImGui::Combo(T("Ícones dos botões", "Button icons"), &s_settings.icons, iconNames, 3))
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
            if (changed)
                Save();
            ImGui::Spacing();
            if (BigButton(T("Voltar", "Back")) || (s_padBack && !ImGui::IsAnyItemActive()))
                SetPage(Page::Main);
            break;
        }

        case Page::Quit:
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::TextWrapped("%s", T("O progresso desde o último salvamento do jogo será perdido.",
                                       "Progress since the game's last save will be lost."));
            ImGui::PopStyleColor();
            FocusFirst();
            if (BigButton(T("Não, voltar", "No, go back"), true) || s_padBack)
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
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.10f, 0.55f, 0.25f, 1.0f));
            ImGui::TextWrapped("%s", s_status.c_str());
            ImGui::PopStyleColor();
        }

        // Button hints.
        ImGui::Spacing();
        ImGui::Separator();
        float r = 11.0f * scale;
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        glyph::Hint(glyph::Button::South, T("Selecionar", "Select"), ps, r, s_bold);
        ImGui::SameLine(0, 22 * scale);
        glyph::Hint(glyph::Button::East, T("Voltar", "Back"), ps, r, s_bold);
        ImGui::SameLine(0, 22 * scale);
        glyph::Hint(glyph::Button::Start, T("Continuar", "Resume"), ps, r, s_bold);
        ImGui::SameLine(0, 22 * scale);
        ImGui::TextUnformatted(T("Esc: fechar", "Esc: close"));
        ImGui::PopStyleColor();
        ImGui::End();
        return keep;
    }
}
