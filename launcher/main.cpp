// Project Vestroia launcher: install the game from the player's ISO, options (settings.ini), bug
// report zip, and start Bakugan.exe. Win32 + D3D11 + Dear ImGui; mouse, keyboard or controller.
//   ProjectVestroia.exe                       the launcher
//   ProjectVestroia.exe --extract-iso <iso> <dir>   extraction only (setup scripts), exit code 0/1
//   ProjectVestroia.exe --report <out.txt> <description> [--saves]   builds the report zip, writes its path to out.txt
//   ProjectVestroia.exe --page <home|achievements|cloud|install|options|keyboard|report>   opens on that page
//   ProjectVestroia.exe --install-iso <iso>   starts the install right away (launcher reopened in the chosen folder)
//   ProjectVestroia.exe --moved-from <dir>    after the install was copied to this folder (relocate.h)
//   ProjectVestroia.exe --prepare / --play    RecompLauncher's setup step and Play, no window (recomp.h)
// Saves in the player's Google Drive: launcher/cloud.cpp (and its --cloud-... command lines).
// Updates: launcher/update.cpp checks GitHub at start and every 15 min (Options: check_updates).
// Controllers (Xbox, DualShock 4, DualSense...) come through vestroia::pad (SDL3), read only while
// the launcher window has the focus.
#include "achievement_ui.h"
#include "cloud.h"
#include "gamepad.h"
#include "google_auth.h"
#include "input_ui.h"
#include "mods.h"
#include "pad_glyphs.h"
#include "rebuild.h"
#include "recomp.h"
#include "relocate.h"
#include "update.h"
#include "vestroia.h"
#include "resource.h"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <commdlg.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

using Microsoft::WRL::ComPtr;
using namespace vestroia;

namespace
{
    // ---- D3D11 ----
    ComPtr<ID3D11Device> g_device;
    ComPtr<ID3D11DeviceContext> g_context;
    ComPtr<IDXGISwapChain> g_swapChain;
    ComPtr<ID3D11RenderTargetView> g_rtv;
    UINT g_resizeWidth = 0, g_resizeHeight = 0;

    void CreateRenderTarget()
    {
        ComPtr<ID3D11Texture2D> back;
        g_swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
        g_device->CreateRenderTargetView(back.Get(), nullptr, &g_rtv);
    }

    bool CreateDevice(HWND hwnd)
    {
        DXGI_SWAP_CHAIN_DESC sd = {};
        sd.BufferCount = 2;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
        HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd,
                                                   &g_swapChain, &g_device, nullptr, &g_context);
        if (hr == DXGI_ERROR_UNSUPPORTED) // no GPU driver: software rasterizer is fine for a launcher
            hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd,
                                               &g_swapChain, &g_device, nullptr, &g_context);
        if (FAILED(hr))
            return false;
        CreateRenderTarget();
        return true;
    }

    // Logo (PNG embedded as RCDATA) -> D3D11 texture via WIC.
    ComPtr<ID3D11ShaderResourceView> g_logo;
    ImVec2 g_logoSize;
    void LoadLogo()
    {
        HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_LOGO), MAKEINTRESOURCEW(10)); // RT_RCDATA
        if (!res)
            return;
        const void* data = LockResource(LoadResource(nullptr, res));
        DWORD size = SizeofResource(nullptr, res);
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
            FAILED(wic->CreateStream(&stream)) ||
            FAILED(stream->InitializeFromMemory(static_cast<BYTE*>(const_cast<void*>(data)), size)) ||
            FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
            FAILED(decoder->GetFrame(0, &frame)) || FAILED(wic->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
            return;
        UINT w = 0, h = 0;
        converter->GetSize(&w, &h);
        std::vector<uint8_t> pixels(size_t(w) * h * 4);
        if (FAILED(converter->CopyPixels(nullptr, w * 4, UINT(pixels.size()), pixels.data())))
            return;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init = { pixels.data(), w * 4, 0 };
        ComPtr<ID3D11Texture2D> tex;
        if (SUCCEEDED(g_device->CreateTexture2D(&td, &init, &tex)) && SUCCEEDED(g_device->CreateShaderResourceView(tex.Get(), nullptr, &g_logo)))
            g_logoSize = ImVec2(float(w), float(h));
    }

    Settings g_settings;
    HWND g_hwnd = nullptr;

    // ---- theme (colors of the logo: red, white, black) ----
    const ImVec4 kRed(0.843f, 0.098f, 0.125f, 1.0f);      // #D71920
    const ImVec4 kRedHover(0.925f, 0.200f, 0.220f, 1.0f);
    const ImVec4 kRedActive(0.650f, 0.060f, 0.090f, 1.0f);
    const ImVec4 kSideHover(0.15f, 0.15f, 0.18f, 1.0f);
    const ImVec4 kSideSelected(0.20f, 0.11f, 0.125f, 1.0f);
    const ImVec4 kSideText(0.91f, 0.91f, 0.93f, 1.0f);
    const ImVec4 kSideMuted(0.58f, 0.58f, 0.63f, 1.0f);
    // These follow the light / dark option (ApplyTheme).
    bool g_dark = false, g_themeChanged = false;
    ImVec4 kInk, kMuted, kOk, kAmber;
    ImVec4 kRedText;               // red text and icons on a card (lighter on dark)
    ImVec4 kPageBg, kCard, kCardBorder;
    ImVec4 kSideBg;
    ImVec4 kKeyTop, kKeyEdge, kKeyBorder; // keycaps
    ImFont* g_fontBody = nullptr;
    ImFont* g_fontBold = nullptr;
    float g_dpi = 1.0f;

    void ApplyTheme()
    {
        bool dark = g_dark = DarkTheme(g_settings.theme);
        auto pick = [dark](ImVec4 light, ImVec4 night) { return dark ? night : light; };
        kInk = pick(ImVec4(0.08f, 0.08f, 0.09f, 1), ImVec4(0.95f, 0.945f, 0.96f, 1));
        kMuted = pick(ImVec4(0.42f, 0.42f, 0.45f, 1), ImVec4(0.65f, 0.635f, 0.685f, 1));
        kOk = pick(ImVec4(0.10f, 0.55f, 0.25f, 1), ImVec4(0.33f, 0.815f, 0.525f, 1));
        kAmber = pick(ImVec4(0.90f, 0.58f, 0.05f, 1), ImVec4(0.96f, 0.68f, 0.20f, 1));
        kRedText = pick(kRed, ImVec4(1.0f, 0.49f, 0.49f, 1));
        kPageBg = pick(ImVec4(0.953f, 0.953f, 0.965f, 1), ImVec4(0.090f, 0.086f, 0.106f, 1));
        kCard = pick(ImVec4(1, 1, 1, 1), ImVec4(0.129f, 0.122f, 0.153f, 1));
        kCardBorder = pick(ImVec4(0.885f, 0.885f, 0.905f, 1), ImVec4(0.204f, 0.196f, 0.239f, 1));
        kSideBg = pick(ImVec4(0.086f, 0.086f, 0.106f, 1), ImVec4(0.051f, 0.047f, 0.063f, 1));
        kKeyTop = pick(ImVec4(0.975f, 0.975f, 0.98f, 1), ImVec4(0.225f, 0.215f, 0.265f, 1));
        kKeyEdge = pick(ImVec4(0.80f, 0.80f, 0.84f, 1), ImVec4(0.10f, 0.095f, 0.12f, 1));
        kKeyBorder = pick(ImVec4(0.74f, 0.74f, 0.78f, 1), ImVec4(0.34f, 0.33f, 0.39f, 1));
        ImGuiStyle& s = ImGui::GetStyle();
        s = ImGuiStyle(); // called again when the theme changes: ScaleAllSizes below is not cumulative
        if (dark)
            ImGui::StyleColorsDark(&s);
        else
            ImGui::StyleColorsLight(&s);
        s.WindowRounding = 0;
        s.ChildRounding = 10;
        s.FrameRounding = 8;
        s.GrabRounding = 8;
        s.FramePadding = ImVec2(12, 8);
        s.ItemSpacing = ImVec2(10, 10);
        s.WindowPadding = ImVec2(24, 24);
        ImVec4* c = s.Colors;
        const ImVec4 hover = pick(ImVec4(1.0f, 0.86f, 0.86f, 1), ImVec4(0.36f, 0.16f, 0.185f, 1));
        const ImVec4 press = pick(ImVec4(1.0f, 0.78f, 0.78f, 1), ImVec4(0.46f, 0.15f, 0.18f, 1));
        const ImVec4 softHover = pick(ImVec4(1.0f, 0.93f, 0.93f, 1), ImVec4(0.235f, 0.160f, 0.190f, 1));
        c[ImGuiCol_WindowBg] = kPageBg;
        c[ImGuiCol_ChildBg] = kPageBg;
        c[ImGuiCol_Text] = kInk;
        c[ImGuiCol_TextDisabled] = kMuted;
        c[ImGuiCol_Border] = pick(ImVec4(0.85f, 0.85f, 0.87f, 1), ImVec4(0.39f, 0.375f, 0.45f, 1));
        c[ImGuiCol_FrameBg] = pick(ImVec4(1, 1, 1, 1), ImVec4(0.165f, 0.157f, 0.196f, 1));
        c[ImGuiCol_FrameBgHovered] = softHover;
        c[ImGuiCol_FrameBgActive] = pick(ImVec4(1.0f, 0.88f, 0.88f, 1), ImVec4(0.30f, 0.17f, 0.20f, 1));
        c[ImGuiCol_CheckboxSelectedBg] = c[ImGuiCol_FrameBg];
        c[ImGuiCol_TableHeaderBg] = pick(ImVec4(0, 0, 0, 0.05f), ImVec4(1, 1, 1, 0.05f));
        c[ImGuiCol_TableRowBgAlt] = pick(ImVec4(0, 0, 0, 0.025f), ImVec4(1, 1, 1, 0.025f));
        c[ImGuiCol_CheckMark] = pick(kRed, kRedText);
        c[ImGuiCol_SliderGrab] = kRed;
        c[ImGuiCol_SliderGrabActive] = pick(kRedActive, kRedHover);
        c[ImGuiCol_Button] = pick(ImVec4(0.90f, 0.90f, 0.92f, 1), ImVec4(0.196f, 0.188f, 0.235f, 1));
        c[ImGuiCol_ButtonHovered] = hover;
        c[ImGuiCol_ButtonActive] = press;
        c[ImGuiCol_Header] = pick(ImVec4(1.0f, 0.90f, 0.90f, 1), ImVec4(0.30f, 0.15f, 0.175f, 1));
        c[ImGuiCol_HeaderHovered] = pick(ImVec4(1.0f, 0.84f, 0.84f, 1), hover);
        c[ImGuiCol_HeaderActive] = press;
        c[ImGuiCol_PlotHistogram] = kRed;
        c[ImGuiCol_NavCursor] = pick(kRed, kRedText);
        c[ImGuiCol_Tab] = pick(ImVec4(0.905f, 0.905f, 0.92f, 1), ImVec4(0.145f, 0.137f, 0.170f, 1));
        c[ImGuiCol_TabHovered] = pick(ImVec4(1.0f, 0.88f, 0.88f, 1), hover);
        c[ImGuiCol_TabSelected] = pick(ImVec4(1, 1, 1, 1), ImVec4(0.196f, 0.188f, 0.235f, 1));
        c[ImGuiCol_TabSelectedOverline] = kRed;
        c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabSelected];
        c[ImGuiCol_TabDimmedSelectedOverline] = kRed;
        c[ImGuiCol_PopupBg] = pick(ImVec4(1, 1, 1, 1), ImVec4(0.150f, 0.143f, 0.180f, 1));
        c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
        c[ImGuiCol_TextSelectedBg] = pick(ImVec4(1.0f, 0.72f, 0.72f, 1), ImVec4(0.55f, 0.16f, 0.19f, 1));
        s.TabRounding = 8;
        s.TabBarBorderSize = 0;
        s.TabBarOverlineSize = 3;
        s.FrameBorderSize = 1;
        s.ScaleAllSizes(g_dpi);
        s.FontScaleDpi = g_dpi;
        BOOL title = dark; // the window's title bar follows (Windows 10 2004 and later, ignored before)
        DwmSetWindowAttribute(g_hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &title, sizeof(title));
    }

    // Once a second: the option changed or, on automatic, Windows switched its theme.
    void TickTheme(bool now)
    {
        static uint64_t last = 0;
        if (!now && GetTickCount64() - last < 1000)
            return;
        last = GetTickCount64();
        if (DarkTheme(g_settings.theme) != g_dark)
            ApplyTheme();
    }

    bool Button(const char* label, ImVec2 size, bool primary = false, bool enabled = true)
    {
        if (!enabled)
            ImGui::BeginDisabled();
        if (primary)
        {
            ImGui::PushStyleColor(ImGuiCol_Button, kRed);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kRedHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, kRedActive);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
            ImGui::PushStyleColor(ImGuiCol_Border, kRedActive);
        }
        bool pressed = ImGui::Button(label, size);
        if (primary)
            ImGui::PopStyleColor(5);
        if (!enabled)
            ImGui::EndDisabled();
        return pressed && enabled;
    }

    // ---- icons: Segoe Fluent Icons / Segoe MDL2 Assets (Windows 10/11), merged into both fonts ----
    bool g_hasIcons = false;
    // "<icon>  <text>" when the icon font is there, the text alone otherwise.
    std::string WithIcon(const char* icon, const char* text) { return g_hasIcons ? std::string(icon) + "  " + text : std::string(text); }
    constexpr const char* kIcoHome = "\uE80F";
    constexpr const char* kIcoInstall = "\uE896";
    constexpr const char* kIcoSettings = "\uE713";
    constexpr const char* kIcoBug = "\uEBE8";
    constexpr const char* kIcoSave = "\uE74E";
    constexpr const char* kIcoLog = "\uE8A5";
    constexpr const char* kIcoQuit = "\uE7E8";
    constexpr const char* kIcoPlay = "\uE768";
    constexpr const char* kIcoCheck = "\uE73E";
    constexpr const char* kIcoWarning = "\uE7BA";
    constexpr const char* kIcoSync = "\uE895";
    constexpr const char* kIcoPad = "\uE7FC";
    constexpr const char* kIcoBuild = "\uE90F";
    constexpr const char* kIcoKeyboard = "\uE765";
    constexpr const char* kIcoVolume = "\uE767";
    constexpr const char* kIcoDisplay = "\uE7F4";
    constexpr const char* kIcoDisk = "\uEDA2";
    constexpr const char* kIcoFolder = "\uE838";
    constexpr const char* kIcoStar = "\uE734";
    constexpr const char* kIcoCloud = "\uE753";
    constexpr const char* kIcoHistory = "\uE81C";
    constexpr const char* kIcoPc = "\uE7F8";
    constexpr const char* kIcoMods = "\uEA86"; // Puzzle

    ImU32 Col(const ImVec4& c, float alpha = 1.0f) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha)); }

    // Card with a thin border and an optional colored stripe on the left; grows with its content.
    struct CardAccent
    {
        ImVec4 color, clip; // clip: visible part of the page
    };
    std::vector<CardAccent> g_cardAccents;
    void BeginCard(const char* id, ImVec4 accent = ImVec4(0, 0, 0, 0))
    {
        const ImVec4 frameBorder = ImGui::GetStyleColorVec4(ImGuiCol_Border);
        const ImVec2 clipMin = ImGui::GetWindowDrawList()->GetClipRectMin(), clipMax = ImGui::GetWindowDrawList()->GetClipRectMax();
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kCard);
        ImGui::PushStyleColor(ImGuiCol_Border, kCardBorder);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12 * g_dpi);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2((accent.w > 0 ? 24 : 20) * g_dpi, 16 * g_dpi));
        ImGui::BeginChild(id, ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders);
        ImGui::PushStyleColor(ImGuiCol_Border, frameBorder); // checkboxes, lists... inside keep their own border
        g_cardAccents.push_back({ accent, ImVec4(clipMin.x, clipMin.y, clipMax.x, clipMax.y) });
    }

    void EndCard()
    {
        const auto [accent, clip] = g_cardAccents.back();
        g_cardAccents.pop_back();
        if (accent.w > 0)
        {
            // Drawn in the card's own list (the parent's is hidden under the card), over the padding.
            ImVec2 a = ImGui::GetWindowPos(), b(a.x + 5 * g_dpi, a.y + ImGui::GetWindowHeight());
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->PushClipRect(ImVec2(a.x, std::max(a.y, clip.y)), ImVec2(b.x, std::max(a.y, std::min(b.y, clip.w))), false);
            dl->AddRectFilled(a, b, Col(accent), 12 * g_dpi, ImDrawFlags_RoundTopLeft | ImDrawFlags_RoundBottomLeft);
            dl->PopClipRect();
        }
        ImGui::PopStyleColor();
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
        ImGui::Dummy(ImVec2(0, 2 * g_dpi));
    }

    // Bold title of a card, with an icon in the accent color.
    void CardTitle(const char* icon, const char* text, ImVec4 color = kInk)
    {
        ImGui::PushFont(g_fontBold, 0.0f);
        if (g_hasIcons && icon)
        {
            ImGui::TextColored(color, "%s", icon);
            ImGui::SameLine(0, 10 * g_dpi);
        }
        ImGui::TextUnformatted(text);
        ImGui::PopFont();
    }

    // Keyboard key drawn as a small keycap.
    void Keycap(const char* text)
    {
        ImVec2 ts = ImGui::CalcTextSize(text);
        float h = ImGui::GetFrameHeight();
        ImVec2 size(std::max(ts.x + 18 * g_dpi, h), h);
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), Col(kKeyEdge), 6 * g_dpi);
        dl->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y - 3 * g_dpi), Col(kKeyTop), 6 * g_dpi);
        dl->AddRect(p, ImVec2(p.x + size.x, p.y + size.y), Col(kKeyBorder), 6 * g_dpi);
        dl->AddText(ImVec2(p.x + (size.x - ts.x) / 2, p.y + (size.y - 3 * g_dpi - ts.y) / 2), Col(kInk), text);
        ImGui::Dummy(size);
    }

    // Status line: round badge with an icon, a title and a muted detail below.
    void StatusRow(const char* icon, ImVec4 color, const std::string& title, const std::string& detail)
    {
        float d = 38 * g_dpi;
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 c(p.x + d / 2, p.y + d / 2);
        dl->AddCircleFilled(c, d / 2, Col(color, 0.14f), 32);
        if (g_hasIcons)
        {
            float fs = 18 * g_dpi;
            ImGui::PushFont(g_fontBody, 18.0f);
            ImVec2 ts = ImGui::CalcTextSize(icon);
            ImGui::PopFont();
            dl->AddText(g_fontBody, fs, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), Col(color), icon);
        }
        else
            dl->AddCircleFilled(c, d / 6, Col(color), 16);
        ImGui::Dummy(ImVec2(d, d));
        ImGui::SameLine(0, 14 * g_dpi);
        ImGui::BeginGroup();
        ImGui::PushFont(g_fontBold, 0.0f);
        ImGui::TextUnformatted(title.c_str());
        ImGui::PopFont();
        if (!detail.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(detail.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
        ImGui::EndGroup();
    }

    // Band at the top of each page: red gradient, rings like the logo's, white title.
    void PageHeader(const char* title, const char* subtitle)
    {
        ImVec2 p = ImGui::GetCursorScreenPos();
        float w = ImGui::GetContentRegionAvail().x, h = 100 * g_dpi;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImU32 a = Col(kRed), b = Col(ImVec4(0.40f, 0.04f, 0.07f, 1));
        dl->AddRectFilledMultiColor(p, ImVec2(p.x + w, p.y + h), a, b, b, a);
        dl->PushClipRect(p, ImVec2(p.x + w, p.y + h), true);
        ImVec2 ring(p.x + w - 90 * g_dpi, p.y + h * 0.5f);
        for (int i = 0; i < 4; ++i)
            dl->AddCircle(ring, (60 + 34 * i) * g_dpi, IM_COL32(255, 255, 255, 30 - 6 * i), 64, (7 - i) * g_dpi);
        dl->PopClipRect();
        dl->AddText(g_fontBold, 30 * g_dpi, ImVec2(p.x + 32 * g_dpi, p.y + 18 * g_dpi), IM_COL32(255, 255, 255, 255), title);
        dl->AddText(g_fontBody, 18 * g_dpi, ImVec2(p.x + 33 * g_dpi, p.y + 60 * g_dpi), IM_COL32(255, 255, 255, 215), subtitle);
        ImGui::Dummy(ImVec2(w, h));
    }

    // Sidebar entry: icon + label on the dark background, red stripe when selected.
    bool NavItem(const char* icon, const char* label, bool selected, float height)
    {
        ImVec2 p = ImGui::GetCursorScreenPos();
        float w = ImGui::GetContentRegionAvail().x;
        bool pressed = ImGui::InvisibleButton(label, ImVec2(w, height), ImGuiButtonFlags_EnableNav);
        bool hovered = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 q(p.x + w, p.y + height);
        if (selected)
        {
            dl->AddRectFilled(p, q, Col(kSideSelected), 8 * g_dpi);
            dl->AddRectFilled(p, ImVec2(p.x + 4 * g_dpi, q.y), Col(kRed), 2 * g_dpi);
        }
        else if (hovered)
            dl->AddRectFilled(p, q, Col(kSideHover), 8 * g_dpi);
        float fs = 19 * g_dpi;
        float y = p.y + (height - fs) / 2 - 1 * g_dpi;
        ImU32 text = Col(selected || hovered ? kSideText : kSideMuted);
        float x = p.x + 18 * g_dpi;
        if (g_hasIcons)
        {
            dl->AddText(g_fontBody, fs, ImVec2(x, y + 1 * g_dpi), selected ? Col(kRedHover) : text, icon);
            x += 34 * g_dpi;
        }
        dl->AddText(selected ? g_fontBold : g_fontBody, fs, ImVec2(x, y), selected ? Col(kSideText) : text, label);
        return pressed;
    }

    void Paragraph(const char* text, ImVec4 color = kInk)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::TextWrapped("%s", text);
        ImGui::PopStyleColor();
    }

    // ---- state ----
    enum class Page { Home, Achievements, Mods, Cloud, Install, Options, Report };
    Page g_page = Page::Home;
    fs::path g_root;              // game root (empty: not installed)
    enum class Version { Missing, Checking, Ok, Mismatch };
    std::atomic<Version> g_version{ Version::Missing };
    std::string g_message;        // last status line (UTF-8)
    bool g_messageError = false;

    // Game executable compiled on this PC (rebuild.h); refreshed with CheckInstall.
    bool g_gamePresent = false;
    std::string g_gameCommit;

    void CheckInstall()
    {
        g_gamePresent = rebuild::GamePresent();
        g_gameCommit = rebuild::GameCommit();
        g_root = FindGameRoot();
        if (g_root.empty())
        {
            g_version = Version::Missing;
            return;
        }
        g_version = Version::Checking;
        fs::path xex = g_root / "game" / "default.xex";
        std::thread([xex] { g_version = Sha256File(xex) == kExpectedXexSha256 ? Version::Ok : Version::Mismatch; }).detach();
    }

    void OpenFolder(const fs::path& path)
    {
        std::error_code ec;
        fs::create_directories(path, ec);
        ShellExecuteW(g_hwnd, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    // Source checkout, launcher not in build\ (update::MainLauncher): set once at start.
    fs::path g_mainLauncher;

    // Opens the launcher in build\ and closes this one.
    void OpenMainLauncher()
    {
        std::wstring cmd = L"\"" + g_mainLauncher.wstring() + L"\"";
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessW(g_mainLauncher.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, g_mainLauncher.parent_path().c_str(), &si, &pi))
        {
            g_message = T("Não foi possível abrir o launcher de build\\.", "Could not open the launcher in build\\.");
            g_messageError = true;
            return;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        PostQuitMessage(0);
    }

    void StartGame()
    {
        // Checkout: the game is always the one in build\ (rebuild::GamePresent looks there too), also for a launcher
        // in build_launcher\, which has no Bakugan.exe next to it.
        const fs::path repo = update::RepoRoot();
        fs::path exe = (repo.empty() ? ExeDir() : repo / "build") / "Bakugan.exe";
        if (!rebuild::GamePresent())
        {
            // The launcher from GitHub comes alone: Bakugan.exe is compiled here from the player's own game files.
            g_message = T("O jogo ainda não foi compilado neste PC: clique em \"RECOMPILAR O JOGO\" no Início.",
                          "The game has not been compiled on this PC yet: press \"BUILD THE GAME\" on Home.");
            g_messageError = true;
            return;
        }
        if (rebuild::Poll() == rebuild::State::Running || relocate::Running())
            return;
        std::wstring cmd = L"\"" + exe.wstring() + L"\"";
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        BOOL started;
        {
            cloud::SwapLock lock; // never while the save is being replaced
            started = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, g_root.c_str(), &si, &pi);
        }
        if (!started)
        {
            g_message = T("Não foi possível abrir o jogo.", "Could not start the game.");
            g_messageError = true;
            return;
        }
        if (cloud::Auto() && google::SignedIn())
            cloud::StartHelper(g_root, pi.dwProcessId); // sends the save when the game closes
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (g_settings.closeOnPlay)
            PostQuitMessage(0);
        else
        {
            g_message = T("Jogo aberto.", "Game started.");
            g_messageError = false;
        }
    }

    // PLAY: the newest save first, when the player keeps them in the Drive. TickCloud starts the game when the sync ends,
    // after kPlayWaitMs at the latest.
    constexpr uint64_t kPlayWaitMs = 8000;
    uint64_t g_playUntil = 0;      // waiting to start the game (0 = no)
    uint64_t g_playFrom = 0;       // cloud::Status::finished at the click
    bool g_cloudLater = false;     // the player left the question for later: no more waiting for it until it is answered

    void Play()
    {
        if (g_playUntil)
            return;
        bool sync = cloud::Auto() && google::SignedIn() && !g_root.empty() && rebuild::GamePresent() && !relocate::Running() && !g_cloudLater;
        if (!sync)
        {
            StartGame();
            return;
        }
        g_playFrom = cloud::Get().finished;
        g_playUntil = GetTickCount64() + kPlayWaitMs;
        g_page = Page::Home;
        g_message.clear();
        cloud::SyncAsync(g_root); // no-op if one is running: that one counts
    }

    // ---- controller -> ImGui (the Win32 backend's XInput path is compiled out) ----
    pad::State g_padPrev;
    bool g_padStart = false, g_padBack = false; // pressed this frame
    bool g_padConnected = false;

    void FeedGamepad()
    {
        ImGuiIO& io = ImGui::GetIO();
        pad::State s;
        g_padConnected = pad::GetMerged(s);
        if (GetForegroundWindow() != g_hwnd)
            s = pad::State{};
        if (g_padConnected)
            io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        else
            io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
        auto key = [&](ImGuiKey k, uint16_t bit) {
            bool now = (s.buttons & bit) != 0, was = (g_padPrev.buttons & bit) != 0;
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
        key(ImGuiKey_GamepadStart, pad::kStart);
        key(ImGuiKey_GamepadBack, pad::kBack);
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
        g_padStart = (s.buttons & pad::kStart) && !(g_padPrev.buttons & pad::kStart);
        g_padBack = (s.buttons & pad::kB) && !(g_padPrev.buttons & pad::kB);
        g_padPrev = s;
    }

    bool PsIcons() { return glyph::PlayStation(g_settings.icons); }

    // ---- install ----
    struct Install
    {
        ExtractProgress progress;
        std::atomic<int> state{ 0 }; // 0 idle, 1 running, 2 done, 3 failed
        std::string error;
        fs::path iso;
    };
    std::unique_ptr<Install> g_install;

    bool PickIso(fs::path& iso)
    {
        wchar_t file[MAX_PATH] = {};
        OPENFILENAMEW ofn = { sizeof(ofn) };
        ofn.hwndOwner = g_hwnd;
        ofn.lpstrFilter = Portuguese() ? L"Imagem de disco do Xbox 360 (*.iso)\0*.iso\0Todos os arquivos\0*.*\0"
                                       : L"Xbox 360 disc image (*.iso)\0*.iso\0All files\0*.*\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrTitle = T(L"Selecione a ISO de Bakugan: Battle Brawlers (Xbox 360)", L"Select your Bakugan: Battle Brawlers (Xbox 360) ISO");
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&ofn))
            return false;
        iso = file;
        return true;
    }

    void StartInstall(const fs::path& iso)
    {
        g_install = std::make_unique<Install>();
        g_install->iso = iso;
        g_install->state = 1;
        Install* job = g_install.get();
        std::thread([job] {
            std::string error;
            bool ok = InstallFromIso(job->iso, InstallRoot(), &job->progress, error);
            job->error = error;
            job->state = ok ? 2 : 3;
        }).detach();
    }

    // ---- install folder (relocate.h) ----
    bool Installing() { return g_install && g_install->state == 1; }
    // Extracting the ISO or copying the install: no update, build or game start meanwhile.
    bool FilesBusy() { return Installing() || relocate::Running(); }
    bool CloudBusy() { return g_playUntil || cloud::Get().working; } // short; the launcher must not restart meanwhile
    fs::path g_movedFrom; // --moved-from: folder the install was copied from

    // ---- updates ----
    constexpr uint64_t kUpdateEveryMs = 15 * 60 * 1000;
    constexpr uint64_t kAutoUpdateDelayMs = 10 * 1000;

    // Automatic update (source checkout): when a new commit shows up and the game is closed, a
    // 10 s countdown in the Home banner, then the same flow as "Update now". Cancel skips that commit.
    uint64_t g_autoUpdateAt = 0;      // tick when the countdown ends (0 = none)
    std::string g_autoUpdateSkipped;  // remote commit the user cancelled

    bool GameRunning()
    {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE)
            return false;
        PROCESSENTRY32W e = { sizeof(e) };
        bool found = false;
        for (BOOL ok = Process32FirstW(snap, &e); ok && !found; ok = Process32NextW(snap, &e))
            found = _wcsicmp(e.szExeFile, L"Bakugan.exe") == 0;
        CloseHandle(snap);
        return found;
    }

    std::string BuildLabel()
    {
        std::string commit = BuildCommit(), date = BuildCommitDate();
        if (commit.size() < 7)
            return T("desconhecida", "unknown");
        return commit.substr(0, 7) + (date.empty() ? "" : " (" + date + ")");
    }

    // Package: a launcher built for the newest commit can be downloaded (GitHub release).
    bool CanSelfUpdate()
    {
        update::Status u = update::Get();
        return update::RepoRoot().empty() && u.state == update::State::Available && !u.sha256.empty();
    }

    void DoUpdate()
    {
        if (FilesBusy() || CloudBusy())
            return;
        if (CanSelfUpdate())
        {
            update::InstallAsync();
            return;
        }
        if (update::RepoRoot().empty())
        {
            std::wstring url = Widen(std::string(kRepoUrl) + "/commits/main");
            ShellExecuteW(g_hwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return;
        }
        std::string error;
        if (update::StartUpdate(error))
            PostQuitMessage(0);
        else
        {
            g_message = std::string(T("Não foi possível iniciar a atualização: ", "Could not start the update: ")) + error;
            g_messageError = true;
        }
    }

    void UpdateButton()
    {
        bool repo = !update::RepoRoot().empty(), self = CanSelfUpdate();
        if (Button(repo || self ? T("Atualizar agora", "Update now") : T("Ver no GitHub", "View on GitHub"), ImVec2(230 * g_dpi, 44 * g_dpi), true))
            DoUpdate();
        if (repo)
            Paragraph(T("O launcher fecha, baixa a versão nova, compila (alguns minutos) e abre de novo. Feche o jogo antes.",
                        "The launcher closes, downloads the new version, builds it (a few minutes) and reopens. Close the game first."), kMuted);
        else if (self)
            Paragraph(T("Baixa o launcher novo do GitHub (alguns segundos) e reabre.", "Downloads the new launcher from GitHub (a few seconds) and reopens."),
                      kMuted);
    }

    // Home: shown only when GitHub has a newer version.
    void UpdateBanner()
    {
        update::Status u = update::Get();
        if (u.state == update::State::Installing || u.state == update::State::Installed)
        {
            BeginCard("update", kRed);
            CardTitle(kIcoSync, T("Baixando a versão nova do launcher...", "Downloading the new launcher..."), kRedText);
            EndCard();
            return;
        }
        if (u.state != update::State::Available)
            return;
        BeginCard("update", kRed);
        if (u.behind > 0)
        {
            char title[128];
            snprintf(title, sizeof(title), T("Nova versão disponível! (%d %s)", "New version available! (%d %s)"), u.behind,
                     u.behind == 1 ? T("mudança", "change") : T("mudanças", "changes"));
            CardTitle(kIcoSync, title, kRedText);
        }
        else
            CardTitle(kIcoSync, T("Nova versão disponível!", "New version available!"), kRedText);
        if (g_autoUpdateAt)
        {
            uint64_t now = GetTickCount64();
            int left = g_autoUpdateAt > now ? int((g_autoUpdateAt - now + 999) / 1000) : 0;
            ImGui::TextColored(kRedText, T("Atualizando automaticamente em %d s...", "Updating automatically in %d s..."), left);
        }
        size_t shown = std::min<size_t>(u.changes.size(), 5);
        for (size_t i = 0; i < shown; ++i)
        {
            ImGui::Bullet();
            ImGui::SameLine();
            ImGui::TextWrapped("%s", u.changes[i].c_str());
        }
        if (u.changes.size() > shown)
            ImGui::TextColored(kMuted, T("... e mais %d", "... and %d more"), int(u.changes.size() - shown));
        ImGui::Spacing();
        UpdateButton();
        if (g_autoUpdateAt && Button(T("Agora não", "Not now"), ImVec2(230 * g_dpi, 0), false))
        {
            g_autoUpdateAt = 0;
            g_autoUpdateSkipped = u.remote;
        }
        EndCard();
    }

    // Options: version, last check, "check now".
    void UpdateStatus()
    {
        update::Status u = update::Get();
        ImGui::TextColored(kMuted, "%s%s", T("Versão: ", "Version: "), BuildLabel().c_str());
        switch (u.state)
        {
        case update::State::Idle:
            break;
        case update::State::Checking:
            ImGui::TextColored(kMuted, "%s", T("Procurando atualizações...", "Checking for updates..."));
            break;
        case update::State::UpToDate:
            ImGui::TextColored(kOk, "%s", T("Você está na versão mais nova.", "You have the newest version."));
            break;
        case update::State::Available:
            ImGui::TextColored(kRedText, T("Nova versão disponível: %s", "New version available: %s"), u.remote.c_str());
            UpdateButton();
            break;
        case update::State::Installing:
        case update::State::Installed:
            ImGui::TextColored(kMuted, "%s", T("Baixando a versão nova do launcher...", "Downloading the new launcher..."));
            break;
        case update::State::Failed:
            ImGui::TextColored(kMuted, "%s", T("Não foi possível verificar agora (sem internet ou sem acesso ao repositório no GitHub).",
                                               "Could not check right now (no internet or no access to the GitHub repository)."));
            ImGui::TextColored(kMuted, "%s", u.error.c_str());
            break;
        }
        if (Button(T("Verificar agora", "Check now"), ImVec2(230 * g_dpi, 0), false, u.state != update::State::Checking))
            update::CheckAsync();
    }

    // ---- game build (rebuild.h) ----
    uint64_t g_rebuildAt = 0;        // tick when the automatic rebuild countdown ends (0 = none)
    std::string g_rebuildSkipped;    // launcher commit the player said "not now" to (or that already ran)

    bool Building() { return rebuild::Poll() == rebuild::State::Running; }

    // The launcher updated itself to a commit the game here was not compiled from.
    bool GameOutdated()
    {
        std::string mine = BuildCommit();
        return g_gamePresent && rebuild::HasSource() && !g_gameCommit.empty() && mine.size() >= 7 && g_gameCommit != mine;
    }

    void StartRebuild()
    {
        if (FilesBusy())
            return;
        g_rebuildAt = 0;
        g_rebuildSkipped = BuildCommit(); // one automatic attempt per launcher version
        std::string error;
        if (rebuild::Start(error))
        {
            g_message = T("Recompilando o jogo: acompanhe na janela do PowerShell que abriu.", "Building the game: follow it in the PowerShell window that opened.");
            g_messageError = false;
        }
        else
        {
            g_message = std::string(T("Não foi possível iniciar a recompilação: ", "Could not start the build: ")) + error;
            g_messageError = true;
        }
    }

    // ---- what an update changes in the game compiled here (rebuild::Plan) ----
    bool PlanCurrent(const rebuild::Plan& p) { return p.from == g_gameCommit && p.to == BuildCommit(); }

    // The plan is known (or could not be made): the automatic rebuild may start.
    bool PlanSettled()
    {
        rebuild::Plan p = rebuild::GetPlan();
        return PlanCurrent(p) && ((p.status == rebuild::Plan::Status::Ready && p.NeedsBuild()) || p.status == rebuild::Plan::Status::Failed);
    }

    // Compiled here -> new version, the parts that are redone and the new commits.
    void PlanDetails(const rebuild::Plan& p)
    {
        ImGui::TextColored(kMuted, T("Compilado aqui: %s  ->  nova versão: %s (%d %s)", "Compiled here: %s  ->  new version: %s (%d %s)"),
                           p.from.substr(0, 7).c_str(), p.to.substr(0, 7).c_str(), std::max(p.commits, 0),
                           p.commits == 1 ? T("mudança", "change") : T("mudanças", "changes"));
        auto item = [](const char* text, bool redo) {
            ImGui::Bullet();
            ImGui::SameLine();
            if (redo)
                ImGui::TextWrapped("%s", text);
            else
                ImGui::TextColored(kOk, "%s", text);
        };
        if (p.engineFiles > 0)
        {
            char line[256];
            snprintf(line, sizeof(line),
                     T("Motor do jogo: %d arquivo(s) alterado(s) - só esses são recompilados (poucos minutos).",
                       "Game engine: %d file(s) changed - only those are recompiled (a few minutes)."),
                     p.engineFiles);
            item(line, true);
        }
        else
            item(T("Motor do jogo: sem mudanças.", "Game engine: no changes."), false);
        if (p.code)
            item(T("Código recompilado do jogo (XenonRecomp): gerado de novo; só os trechos diferentes voltam a compilar (5 a 20 minutos).",
                   "Recompiled game code (XenonRecomp): generated again; only the parts that differ compile again (5 to 20 minutes)."),
                 true);
        else
            item(T("Código recompilado do jogo: sem mudanças (reaproveitado).", "Recompiled game code: no changes (reused)."), false);
        if (p.shaders)
            item(T("Shaders: traduzidos de novo (1 a 2 minutos).", "Shaders: translated again (1 to 2 minutes)."), true);
        else
            item(T("Shaders: sem mudanças (reaproveitados).", "Shaders: no changes (reused)."), false);
        if (p.otherFiles > 0)
            ImGui::TextColored(kMuted, T("+ %d arquivo(s) do launcher/documentação, que não entram no jogo.", "+ %d launcher/documentation file(s), not part of the game."),
                               p.otherFiles);
        size_t shown = std::min<size_t>(p.titles.size(), 5);
        for (size_t i = 0; i < shown; ++i)
            ImGui::TextColored(kMuted, "  - %s", p.titles[i].c_str());
        if (p.commits > int(shown) && shown > 0)
            ImGui::TextColored(kMuted, T("  ... e mais %d", "  ... and %d more"), p.commits - int(shown));
    }

    // Keeps the plan current while the game is outdated; an update that does not touch the game only moves
    // game_build.txt to the new commit.
    void TickPlan()
    {
        if (!GameOutdated() || Building() || FilesBusy())
            return;
        rebuild::Plan p = rebuild::GetPlan();
        if (p.status == rebuild::Plan::Status::Checking)
            return;
        if (!PlanCurrent(p))
        {
            rebuild::AnalyzeAsync(g_settings.checkUpdates);
            return;
        }
        static std::string markFailed; // commit MarkCurrent already failed for (no retry loop)
        if (p.status == rebuild::Plan::Status::Ready && !p.NeedsBuild() && markFailed != p.to)
        {
            std::string error;
            if (rebuild::MarkCurrent(error))
            {
                g_rebuildAt = 0;
                CheckInstall();
                g_message = T("Atualização instalada: ela não muda o jogo, então nada precisou ser recompilado.",
                              "Update installed: it does not change the game, so nothing had to be rebuilt.");
                g_messageError = false;
            }
            else
            {
                markFailed = p.to;
                g_message = std::string(T("Não foi possível marcar o jogo como atualizado: ", "Could not mark the game as updated: ")) + error;
                g_messageError = true;
            }
        }
    }

    // Options: the game compiled on this PC and what the launcher's version would change in it.
    void GameBuildStatus()
    {
        if (!g_gamePresent)
        {
            ImGui::TextColored(kMuted, "%s", T("Ainda não compilado (veja o Início).", "Not compiled yet (see Home)."));
            return;
        }
        std::string built = rebuild::GameBuilt();
        if (g_gameCommit.size() >= 7)
            ImGui::TextColored(kMuted, T("Versão do jogo: %s%s%s", "Game version: %s%s%s"), g_gameCommit.substr(0, 7).c_str(),
                               built.empty() ? "" : T(" - compilado em ", " - compiled on "), built.c_str());
        else if (!update::RepoRoot().empty())
            ImGui::TextColored(kMuted, "%s", T("Compilado na pasta de desenvolvimento (build.cmd).", "Compiled in the development folder (build.cmd)."));
        if (Building())
            ImGui::TextColored(kRedText, "%s", T("Recompilando agora...", "Building now..."));
        else if (!GameOutdated())
            ImGui::TextColored(kOk, "%s", T("Em dia com o launcher: nada para recompilar.", "Up to date with the launcher: nothing to rebuild."));
        else
        {
            rebuild::Plan p = rebuild::GetPlan();
            if (PlanCurrent(p) && p.status == rebuild::Plan::Status::Ready)
                PlanDetails(p);
            else if (PlanCurrent(p) && p.status == rebuild::Plan::Status::Failed)
                ImGui::TextColored(kMuted, "%s%s", T("Não deu para comparar as versões: ", "Could not compare the versions: "), p.error.c_str());
            else
                ImGui::TextColored(kMuted, "%s", T("Vendo o que mudou...", "Checking what changed..."));
            if (Button(T("Atualizar o jogo agora", "Update the game now"), ImVec2(230 * g_dpi, 0), false, PlanSettled()))
                StartRebuild();
        }
    }

    // Home: build the game (first time), its progress, or the rebuild after an update.
    void RebuildPanel(bool installed)
    {
        if (Building())
        {
            BeginCard("rebuild", kAmber);
            CardTitle(kIcoBuild, T("Recompilando o jogo...", "Building the game..."), kAmber);
            Paragraph(T("Acompanhe na janela do PowerShell que abriu. Na primeira vez leva de 15 a 40 minutos; nas atualizações, só o que "
                        "mudou é refeito. O JOGAR volta quando terminar.",
                        "Follow it in the PowerShell window that opened. The first time takes 15 to 40 minutes; updates redo only what "
                        "changed. PLAY comes back when it is done."),
                      kMuted);
            EndCard();
            return;
        }
        if (installed && !g_gamePresent)
        {
            BeginCard("rebuild", kRed);
            CardTitle(kIcoBuild, T("Falta compilar o jogo neste PC", "The game is not compiled on this PC yet"), kRedText);
            Paragraph(T("O Project Vestroia não distribui o jogo: o código dele é recompilado aqui, a partir da SUA pasta game. Na "
                        "primeira vez são instaladas as ferramentas de compilação (Visual Studio Build Tools, LLVM, CMake, Ninja, Python e "
                        "Git: ~8 GB no disco C:; o Windows pode pedir permissão de administrador) e leva de 15 a 40 minutos. Depois, as "
                        "atualizações recompilam só o que mudou.",
                        "Project Vestroia does not distribute the game: its code is recompiled here from YOUR game folder. The first time "
                        "installs the build tools (Visual Studio Build Tools, LLVM, CMake, Ninja, Python and Git: ~8 GB on drive C:; "
                        "Windows may ask for administrator permission) and takes 15 to 40 minutes. After that, updates rebuild only what "
                        "changed."),
                      kMuted);
            ImGui::Spacing();
            ImGui::PushFont(g_fontBold, 22.0f);
            if (Button(WithIcon(kIcoBuild, T("RECOMPILAR O JOGO", "BUILD THE GAME")).c_str(), ImVec2(330 * g_dpi, 56 * g_dpi), true,
                       !InTempFolder(ExeDir())))
                StartRebuild();
            ImGui::PopFont();
            EndCard();
            return;
        }
        if (GameOutdated())
        {
            rebuild::Plan plan = rebuild::GetPlan();
            bool ready = PlanCurrent(plan) && plan.status == rebuild::Plan::Status::Ready;
            BeginCard("rebuild", kAmber);
            const char* title;
            if (!PlanCurrent(plan) || plan.status == rebuild::Plan::Status::Checking)
                title = T("O jogo tem atualização: vendo o que mudou desde a versão compilada aqui...",
                          "The game has an update: checking what changed since the version compiled here...");
            else if (ready && !plan.NeedsBuild())
                title = T("Esta atualização não muda o jogo: nada para recompilar.", "This update does not change the game: nothing to rebuild.");
            else if (ready)
                title = T("O jogo tem atualização: só o que mudou é recompilado.", "The game has an update: only what changed is rebuilt.");
            else
                title = T("O jogo tem atualização: falta recompilar (alguns minutos).", "The game has an update: it needs a rebuild (a few minutes).");
            CardTitle(kIcoBuild, title, kAmber);
            if (ready)
                PlanDetails(plan);
            else if (PlanCurrent(plan) && plan.status == rebuild::Plan::Status::Failed)
                ImGui::TextColored(kMuted, "%s%s", T("Não deu para comparar as versões: ", "Could not compare the versions: "), plan.error.c_str());
            if (g_rebuildAt)
            {
                uint64_t now = GetTickCount64();
                int left = g_rebuildAt > now ? int((g_rebuildAt - now + 999) / 1000) : 0;
                ImGui::TextColored(kRedText, T("Recompilando automaticamente em %d s...", "Rebuilding automatically in %d s..."), left);
            }
            ImGui::Spacing();
            if (Button(T("Recompilar agora", "Rebuild now"), ImVec2(230 * g_dpi, 44 * g_dpi), true))
                StartRebuild();
            if (g_rebuildAt)
            {
                ImGui::SameLine();
                if (Button(T("Agora não", "Not now"), ImVec2(180 * g_dpi, 44 * g_dpi), false))
                {
                    g_rebuildAt = 0;
                    g_rebuildSkipped = BuildCommit();
                }
            }
            EndCard();
        }
    }

    // ---- pages ----
    void TempFolderWarning();
    void MainLauncherCard();
    void MovedCard();
    bool CanPlay() { return (g_version == Version::Ok || g_version == Version::Mismatch) && g_gamePresent && !Building() && !FilesBusy(); }

    // ---- saves in Google Drive (cloud.h) ----
    std::string WhenText(int64_t time)
    {
        if (time <= 0)
            return T("data desconhecida", "unknown date");
        time_t t = time_t(time), today = ::time(nullptr);
        tm a = {}, b = {};
        localtime_s(&a, &t);
        localtime_s(&b, &today);
        char text[64];
        if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday)
            strftime(text, sizeof(text), T("hoje, %H:%M", "today, %H:%M"), &a);
        else
            strftime(text, sizeof(text), T("%d/%m/%Y, %H:%M", "%Y-%m-%d, %H:%M"), &a);
        return text;
    }

    bool Question() { return cloud::Get().result == cloud::Result::Question && google::SignedIn(); }

    std::vector<cloud::Backup> g_backups;
    bool g_backupsStale = true;

    void StartSync(const cloud::Choice& choice = {})
    {
        if (!g_root.empty() && google::SignedIn() && !relocate::Running())
            cloud::SyncAsync(g_root, choice);
    }

    // Every frame: end of a sign-in or of a sync, and the game waiting for it.
    void TickCloud()
    {
        static uint64_t seen = 0;
        std::string error;
        switch (google::LoginState(&error))
        {
        case google::Login::Done:
            g_message = T("Conectado ao Google Drive.", "Connected to Google Drive.");
            g_messageError = false;
            g_cloudLater = false;
            SetForegroundWindow(g_hwnd);
            StartSync();
            break;
        case google::Login::Failed:
            g_message = std::string(T("Não foi possível entrar com o Google: ", "Could not sign in with Google: ")) + error;
            g_messageError = true;
            SetForegroundWindow(g_hwnd);
            break;
        default:
            break;
        }
        cloud::Status st = cloud::Get();
        if (!st.working && st.finished != seen)
        {
            seen = st.finished;
            g_backupsStale = true;
            if (st.result != cloud::Result::Question)
                g_cloudLater = false;
            std::string text;
            if (st.downloaded)
                text = T("Save mais novo recebido do Google Drive.", "Newer save received from Google Drive.");
            if (st.achievements > 0)
                text += (text.empty() ? "" : " ") + std::to_string(st.achievements) +
                        (st.achievements == 1 ? T(" conquista recebida de outro PC.", " achievement received from another PC.")
                                              : T(" conquistas recebidas de outro PC.", " achievements received from another PC."));
            if (!text.empty())
                g_message = text, g_messageError = false;
            if (st.result == cloud::Result::SignedOut && !google::SignedIn())
            {
                g_message = T("O Google desconectou este PC. Entre de novo em \"Nuvem\" para continuar guardando seus saves no Drive.",
                              "Google disconnected this PC. Sign in again in \"Cloud\" to go on keeping your saves in the Drive.");
                g_messageError = true;
            }
        }
        if (!g_playUntil)
            return;
        if (!st.working && st.finished != g_playFrom)
        {
            g_playUntil = 0;
            if (st.result == cloud::Result::Question)
                g_page = Page::Home; // the card asks; PLAY again after answering
            else
                StartGame();
        }
        else if (GetTickCount64() >= g_playUntil)
        {
            g_playUntil = 0;
            cloud::Cancel();
            StartGame();
        }
    }

    // Two different saves: the player picks one. On Home and on the cloud page.
    void QuestionCard()
    {
        if (!Question())
            return;
        cloud::Status st = cloud::Get();
        if (g_cloudLater)
        {
            BeginCard("later", kAmber);
            CardTitle(kIcoWarning, T("Falta escolher qual save usar", "You still have to choose a save"), kAmber);
            Paragraph(T("Até lá o jogo usa o save deste PC, e nada é enviado para o Google Drive.",
                        "Until then the game uses the save on this PC, and nothing is sent to Google Drive."), kMuted);
            if (Button(T("Escolher agora", "Choose now"), ImVec2(220 * g_dpi, 0)))
                g_cloudLater = false;
            EndCard();
            return;
        }
        BeginCard("question", kAmber);
        const bool missing = st.why == cloud::Why::LocalMissing;
        bool local = false;
        int64_t newest = 0;
        int newestCount = 0;
        for (const cloud::Version& v : st.versions)
            local |= v.local, newest = std::max(newest, v.time);
        for (const cloud::Version& v : st.versions)
            newestCount += v.time == newest;
        if (newestCount > 1)
            newest = -1; // a tie: none is marked
        CardTitle(kIcoCloud, local ? T("Qual save você quer usar?", "Which save do you want to use?")
                                   : T("O save deste PC sumiu ou está danificado", "The save on this PC is gone or damaged"), kAmber);
        Paragraph(!local || missing ? T("O Google Drive tem um save seu. Você pode trazer ele de volta.", "Google Drive has a save of yours. You can bring it back.")
                  : st.why == cloud::Why::FirstTime
                      ? T("Este PC e o seu Google Drive têm saves diferentes. Escolha com qual continuar.", "This PC and your Google Drive have different saves. Choose which one to go on with.")
                      : T("Você jogou em dois PCs sem sincronizar entre eles. Escolha com qual save continuar.",
                          "You played on two PCs without syncing in between. Choose which save to go on with."),
                  kMuted);
        ImGui::Spacing();
        const bool busy = st.working;
        int n = int(st.versions.size());
        if (n && ImGui::BeginTable("versions", std::min(n, 3), ImGuiTableFlags_SizingStretchSame))
        {
            for (int i = 0; i < n; i++)
            {
                const cloud::Version& v = st.versions[i];
                ImGui::TableNextColumn();
                ImGui::PushID(i);
                ImGui::Dummy(ImVec2(0, 0)); // the table would align the text of this column with the button of the previous one
                StatusRow(v.local ? kIcoPc : kIcoCloud, v.time == newest && n > 1 ? kOk : kMuted, v.local ? T("Neste PC", "On this PC") : T("No Google Drive", "In Google Drive"),
                          WhenText(v.time) + (v.time == newest && n > 1 ? T(" (mais novo)", " (newest)") : "") + (v.local ? std::string(T("\nO que está neste computador", "\nThe one on this computer")) : std::string(T("\nEnviado por ", "\nSent by ")) + v.pc));
                if (Button(local ? T("Usar este", "Use this one") : T("Trazer de volta", "Bring it back"), ImVec2(200 * g_dpi, 42 * g_dpi), true, !busy))
                {
                    cloud::Choice c;
                    c.made = true, c.local = v.local, c.rev = v.rev;
                    for (const cloud::Version& o : st.versions)
                        if (!o.local)
                            c.shown.push_back(o.rev);
                    if (GameRunning())
                        g_message = T("Feche o jogo antes de escolher o save.", "Close the game before choosing the save."), g_messageError = true;
                    else
                        StartSync(c);
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::Spacing();
        if (local)
            Paragraph(T("O que você não escolher fica guardado em Nuvem > Cópias neste PC. As conquistas dos dois são mantidas.",
                        "The one you do not choose is kept in Cloud > Copies on this PC. The achievements of both are kept."), kMuted);
        if (Button(T("Decidir depois", "Decide later"), ImVec2(200 * g_dpi, 0), false, !busy))
            g_cloudLater = true;
        EndCard();
    }

    // One line about the cloud: icon color, title, detail.
    void CloudState(ImVec4& color, std::string& title, std::string& detail)
    {
        cloud::Status st = cloud::Get();
        static int64_t last = 0;
        static uint64_t at = 0, seen = ~0ull;
        if (seen != st.finished || GetTickCount64() - at > 3000) // the helper of the last game writes it too
            last = cloud::LastSync(g_root.empty() ? InstallRoot() : g_root), at = GetTickCount64(), seen = st.finished;
        std::string when = last ? std::string(T("Última sincronização: ", "Last sync: ")) + WhenText(last) : std::string(T("Ainda não sincronizado.", "Not synced yet."));
        color = kOk, title = T("Saves e conquistas no Google Drive", "Saves and achievements in Google Drive"), detail = when;
        if (st.working)
            color = kMuted, title = T("Sincronizando com o Google Drive...", "Syncing with Google Drive...");
        else if (g_root.empty())
            color = kMuted, detail = T("A sincronização começa depois de instalar o jogo.", "Syncing starts once the game is installed.");
        else
            switch (st.result)
            {
            case cloud::Result::Question: color = kAmber, title = T("Google Drive: falta escolher o save", "Google Drive: a save has to be chosen"); break;
            case cloud::Result::Offline: color = kMuted, title = T("Google Drive: sem conexão agora", "Google Drive: no connection right now"), detail = T("O save será enviado depois. ", "The save will be sent later. ") + when; break;
            case cloud::Result::GameRunning: color = kMuted, title = T("Google Drive: espera o jogo fechar", "Google Drive: waiting for the game to close"); break;
            case cloud::Result::Failed: color = kRedText, title = T("Google Drive: não foi possível sincronizar", "Google Drive: could not sync"), detail = st.error; break;
            default:
                if (!last)
                    color = kMuted;
            }
    }

    void PageCloud()
    {
        const ImVec2 wide(280 * g_dpi, 48 * g_dpi);
        if (!google::Available())
        {
            BeginCard("none", kAmber);
            CardTitle(kIcoCloud, T("Esta versão do launcher não tem o login do Google", "This launcher was built without the Google sign-in"), kAmber);
            Paragraph(T("Use o launcher baixado do GitHub para guardar os saves no seu Google Drive.", "Use the launcher downloaded from GitHub to keep your saves in your Google Drive."), kMuted);
            EndCard();
            return;
        }
        static bool waiting = false;
        if (!google::SignedIn())
        {
            BeginCard("login", kRed);
            CardTitle(kIcoCloud, T("Guarde seus saves no seu Google Drive", "Keep your saves in your Google Drive"), kRedText);
            Paragraph(T("Seu progresso e suas conquistas vão para uma pasta no seu Google Drive e voltam em qualquer PC em que você entrar. É grátis.",
                        "Your progress and achievements go to a folder in your Google Drive and come back on any PC where you sign in. It is free."));
            for (const char* line : { T("Busca o save mais novo antes de abrir o jogo e envia quando você fecha.", "Gets the newest save before the game starts and sends it when you close the game."),
                                      T("O launcher só vê os arquivos que ele mesmo criou no Drive, e nada mais.", "The launcher only sees the files it created in the Drive, nothing else."),
                                      T("O save antigo nunca é apagado sem deixar uma cópia.", "An old save is never replaced without keeping a copy.") })
            {
                ImGui::Bullet();
                ImGui::SameLine();
                Paragraph(line, kMuted);
            }
            ImGui::Spacing();
            google::Login login = google::LoginNow();
            if (login == google::Login::Waiting)
            {
                ImGui::TextColored(kAmber, "%s", T("Continue no navegador: entre na sua conta e permita o acesso.", "Go on in the browser: sign in and allow the access."));
                if (Button(T("Cancelar", "Cancel"), ImVec2(180 * g_dpi, 0)))
                    google::CancelLogin();
            }
            else if (Button(WithIcon(kIcoCloud, T("Entrar com o Google", "Sign in with Google")).c_str(), wide, true))
            {
                g_message.clear();
                google::LoginAsync();
            }
            EndCard();
            waiting = true;
        }
        else
        {
            if (waiting)
                waiting = false, g_backupsStale = true;
            QuestionCard();
            cloud::Status st = cloud::Get();
            ImVec4 color;
            std::string title, detail, account = google::Account();
            CloudState(color, title, detail);
            BeginCard("cloud", color);
            StatusRow(kIcoCloud, color, title, detail + (account.empty() ? "" : std::string("\n") + T("Conta: ", "Account: ") + account));
            ImGui::Spacing();
            if (Button(WithIcon(kIcoSync, T("Sincronizar agora", "Sync now")).c_str(), wide, true, !st.working && !g_root.empty() && !relocate::Running()))
                StartSync();
            ImGui::SameLine(0, 24 * g_dpi);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (wide.y - ImGui::GetFrameHeight()) / 2);
            bool automatic = cloud::Auto();
            if (ImGui::Checkbox(T("Sincronizar sozinho", "Sync by itself"), &automatic))
                cloud::SetAuto(automatic);
            Paragraph(automatic ? T("Ao abrir o launcher, antes de jogar e quando o jogo fecha.", "When the launcher opens, before playing and when the game closes.")
                                : T("Desligado: o save só vai e volta quando você clica em \"Sincronizar agora\".", "Off: the save only travels when you press \"Sync now\"."), kMuted);
            EndCard();
        }
        // Copies made before a save was replaced.
        static fs::path loadedFrom;
        if (g_backupsStale || loadedFrom != g_root)
        {
            g_backupsStale = false;
            loadedFrom = g_root;
            g_backups = g_root.empty() ? std::vector<cloud::Backup>() : cloud::Backups(g_root);
        }
        if (!g_backups.empty())
        {
            BeginCard("copies");
            CardTitle(kIcoHistory, T("Cópias neste PC", "Copies on this PC"), kRedText);
            Paragraph(T("Feitas antes de trocar o save. Restaurar também guarda o save atual aqui.", "Made before a save was replaced. Restoring keeps the current save here too."), kMuted);
            if (ImGui::BeginTable("copies", 4, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg))
            {
                ImGui::TableSetupColumn(T("Save de", "Save from"), 0, 2.2f);
                ImGui::TableSetupColumn("PC", 0, 2.2f);
                ImGui::TableSetupColumn(T("Guardado em", "Kept on"), 0, 2.2f);
                ImGui::TableSetupColumn("##do", 0, 1.6f);
                ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                ImGui::TableHeadersRow();
                ImGui::PopItemFlag();
                for (size_t i = 0; i < g_backups.size(); i++)
                {
                    const cloud::Backup b = g_backups[i];
                    ImGui::PushID(int(i));
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(WhenText(b.time).c_str());
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextColored(kMuted, "%s", b.pc.empty() ? "?" : b.pc.c_str());
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextColored(kMuted, "%s", WhenText(b.saved).c_str());
                    ImGui::TableNextColumn();
                    if (Button(T("Restaurar", "Restore"), ImVec2(-1, 0), false, !CloudBusy() && b.time > 0))
                    {
                        std::string error;
                        if (cloud::Restore(g_root, b.file, error))
                        {
                            g_message = std::string(T("Save restaurado: ", "Save restored: ")) + WhenText(b.time) + ".";
                            g_messageError = false;
                            if (cloud::Auto())
                                StartSync();
                        }
                        else
                            g_message = std::string(T("Não foi possível restaurar: ", "Could not restore: ")) + error, g_messageError = true;
                        g_backupsStale = true;
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            EndCard();
        }
        if (google::SignedIn())
        {
            BeginCard("account");
            CardTitle(nullptr, T("Conta", "Account"));
            if (Button(T("Sair neste PC", "Sign out on this PC"), ImVec2(220 * g_dpi, 0), false, !CloudBusy()))
            {
                google::SignOut();
                g_cloudLater = false;
                g_message = T("Você saiu. Os saves continuam neste PC e no seu Google Drive.", "Signed out. The saves stay on this PC and in your Google Drive.");
                g_messageError = false;
            }
            ImGui::SameLine(0, 12 * g_dpi);
            if (Button(T("Permissões na conta Google", "Permissions in the Google account"), ImVec2(300 * g_dpi, 0)))
                ShellExecuteW(g_hwnd, L"open", Widen(google::PermissionsUrl()).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            Paragraph(T("Sair vale só para este PC. Tirar a permissão na conta Google desconecta todos os seus PCs.",
                        "Signing out only affects this PC. Removing the permission in the Google account disconnects all your PCs."), kMuted);
            EndCard();
        }
    }

    // Home: game files, compiled game and controller at a glance.
    void StatusCard()
    {
        BeginCard("status");
        CardTitle(nullptr, T("Estado", "Status"));
        std::string folder = g_root.empty() ? std::string() : std::string(T("Pasta: ", "Folder: ")) + Narrow(g_root.wstring());
        switch (g_version.load())
        {
        case Version::Missing:
            StatusRow(kIcoWarning, kRedText, T("Jogo não instalado", "Game not installed"),
                      T("Use \"Instalar jogo\" e escolha a sua ISO (versão americana).", "Use \"Install game\" and pick your ISO (USA version)."));
            break;
        case Version::Checking:
            StatusRow(kIcoSync, kMuted, T("Verificando os arquivos do jogo...", "Checking the game files..."), folder);
            break;
        case Version::Ok:
            StatusRow(kIcoCheck, kOk, T("Jogo instalado - versão americana (USA) confirmada", "Game installed - USA version confirmed"), folder);
            break;
        case Version::Mismatch:
            StatusRow(kIcoWarning, kAmber, T("O default.xex não é a versão americana", "default.xex is not the USA version"),
                      T("O jogo pode não funcionar. ", "The game may not work. ") + folder);
            break;
        }
        std::string built = rebuild::GameBuilt();
        std::string version = g_gameCommit.size() >= 7 ? std::string(T("Versão ", "Version ")) + g_gameCommit.substr(0, 7) +
                                                             (built.empty() ? "" : std::string(T(" - compilado em ", " - compiled on ")) + built)
                                                       : std::string(T("Compilado na pasta de desenvolvimento.", "Compiled in the development folder."));
        if (Building())
            StatusRow(kIcoSync, kAmber, T("Recompilando o jogo...", "Building the game..."), T("Acompanhe na janela do PowerShell.", "Follow it in the PowerShell window."));
        else if (!g_gamePresent)
            StatusRow(kIcoBuild, kRedText, T("Jogo ainda não compilado neste PC", "Game not compiled on this PC yet"),
                      T("O código do jogo é recompilado aqui a partir da sua pasta game.", "The game's code is recompiled here from your game folder."));
        else if (GameOutdated())
            StatusRow(kIcoBuild, kAmber, T("Atualização do jogo pendente", "Game update pending"), version);
        else
            StatusRow(kIcoBuild, kOk, T("Jogo compilado e em dia", "Game compiled and up to date"), version);
        if (google::Available() && google::SignedIn())
        {
            ImVec4 color;
            std::string title, detail;
            CloudState(color, title, detail);
            StatusRow(kIcoCloud, color, title, detail);
        }
        else if (google::Available())
            StatusRow(kIcoCloud, kMuted, T("Saves só neste PC", "Saves only on this PC"),
                      T("Entre com o Google em \"Nuvem\" para ter seus saves e conquistas em qualquer PC.", "Sign in with Google in \"Cloud\" to have your saves and achievements on any PC."));
        std::string pads = pad::Describe();
        if (g_padConnected && !pads.empty())
            StatusRow(kIcoPad, kOk, T("Controle conectado", "Controller connected"), pads);
        else
            StatusRow(kIcoPad, kMuted, T("Nenhum controle conectado", "No controller connected"),
                      T("Xbox, PS4 e PS5 funcionam por USB ou Bluetooth (ou jogue no teclado).",
                        "Xbox, PS4 and PS5 pads work over USB or Bluetooth (or play on the keyboard)."));
        EndCard();
    }

    // Home: in-game shortcuts as keycaps.
    void ShortcutsCard()
    {
        BeginCard("keys");
        CardTitle(kIcoKeyboard, T("Atalhos no jogo", "In-game shortcuts"), kMuted);
        auto row = [](std::initializer_list<const char*> keys, const char* what) {
            bool first = true;
            for (const char* k : keys)
            {
                if (!first)
                    ImGui::SameLine(0, 6 * g_dpi);
                Keycap(k);
                first = false;
            }
            ImGui::SameLine(0, 12 * g_dpi);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kMuted, "%s", what);
        };
        if (ImGui::BeginTable("keys", 2, ImGuiTableFlags_SizingStretchSame))
        {
            ImGui::TableNextColumn();
            row({ "Esc", "F1" }, T("menu de pausa (ou o botão PS/Xbox)", "pause menu (or the PS/Xbox button)"));
            ImGui::TableNextColumn();
            row({ "Alt+Enter", "F11" }, T("tela cheia", "fullscreen"));
            ImGui::TableNextColumn();
            row({ "F3" }, T("contador de FPS", "FPS counter"));
            ImGui::TableNextColumn();
            row({ "F12" }, T("marcar um problema no log", "mark a problem in the log"));
            ImGui::EndTable();
        }
        EndCard();
    }

    void PageHome()
    {
        QuestionCard();
        MovedCard();
        if (!g_mainLauncher.empty())
            MainLauncherCard();
        else
            UpdateBanner();
        if (InTempFolder(ExeDir()))
            TempFolderWarning();
        bool installed = g_version == Version::Ok || g_version == Version::Mismatch;
        RebuildPanel(installed);
        StatusCard();
        ShortcutsCard();
    }

    // A launcher of the checkout outside build\ (build_launcher\ = launcher only): no game next to it, and updating from
    // here rebuilds build\ and leaves this one old (it used to update over and over).
    void MainLauncherCard()
    {
        BeginCard("mainlauncher", kRed);
        CardTitle(kIcoWarning, T("Launcher da pasta errada", "Launcher from the wrong folder"), kRedText);
        Paragraph(T("Este launcher não é o que as atualizações mantêm em dia: atualizar daqui recompila o de build\\ e este "
                    "continua velho. Por isso a atualização automática fica desligada aqui. Use o launcher de build\\.",
                    "This launcher is not the one updates keep current: updating from here rebuilds the one in build\\ and this "
                    "one stays old, so automatic updates are off here. Use the launcher in build\\."));
        ImGui::TextColored(kMuted, "%s", Narrow(g_mainLauncher.wstring()).c_str());
        ImGui::Spacing();
        if (Button(T("Abrir o launcher de build\\", "Open the launcher in build\\"), ImVec2(300 * g_dpi, 44 * g_dpi), true))
            OpenMainLauncher();
        EndCard();
    }

    // The launcher was opened straight from the browser (or from inside a zip): that folder is temporary and
    // gets emptied, taking game\ and the saves with it.
    void TempFolderWarning()
    {
        BeginCard("temp", kRed);
        CardTitle(kIcoWarning, T("Pasta temporária", "Temporary folder"), kRedText);
        Paragraph(T("Este launcher está rodando de uma pasta temporária (aberto direto pelo navegador ou de dentro do .zip). "
                    "Essa pasta é apagada sozinha, junto com o jogo e os saves. Escolha outra pasta em \"Instalar jogo\".",
                    "This launcher is running from a temporary folder (opened straight from the browser or from inside the .zip). "
                    "That folder is cleaned automatically, taking the game and your saves with it. Choose another folder in "
                    "\"Install game\"."));
        ImGui::TextColored(kMuted, "%s", (std::string(T("Pasta atual: ", "Current folder: ")) + Narrow(ExeDir().wstring())).c_str());
        EndCard();
    }

    // ---- "Where to install" ----
    std::vector<relocate::Volume> g_volumes;
    uint64_t g_volumesAt = 0;
    fs::path g_customFolder; // "Another folder..."
    fs::path g_chosen;       // empty: the launcher's folder

    std::string Gigabytes(uint64_t bytes) { return std::to_string(bytes >> 30) + " GB"; }

    std::string FolderLabel(const fs::path& folder, const relocate::Volume& v)
    {
        return Narrow(folder.wstring()) + "   (" + (v.label.empty() ? "" : v.label + ", ") + Gigabytes(v.freeBytes) + T(" livres)", " free)");
    }

    // Disk/folder choice. Returns the folder to use, empty for the launcher's own.
    void FolderChoice()
    {
        if (!g_volumesAt || GetTickCount64() - g_volumesAt > 5000)
        {
            g_volumes = relocate::Volumes();
            g_volumesAt = GetTickCount64();
        }
        fs::path here = ExeDir();
        std::string current = std::string(T("Pasta atual: ", "Current folder: ")) + FolderLabel(here, relocate::VolumeOf(here));
        std::string shown = g_chosen.empty() ? current : FolderLabel(g_chosen, relocate::VolumeOf(g_chosen));
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##folder", shown.c_str(), ImGuiComboFlags_HeightLarge))
        {
            if (ImGui::Selectable(current.c_str(), g_chosen.empty()))
                g_chosen.clear();
            for (const relocate::Volume& v : g_volumes)
            {
                fs::path folder = v.root / "ProjectVestroia";
                if (relocate::SameFolder(folder, here))
                    continue;
                std::string label = FolderLabel(folder, v);
                if (!v.usable)
                    label += " - " + v.fileSystem + T(": não serve, precisa ser NTFS", ": cannot be used, it must be NTFS");
                if (ImGui::Selectable(label.c_str(), g_chosen == folder, v.usable ? 0 : ImGuiSelectableFlags_Disabled))
                    g_chosen = folder;
            }
            if (!g_customFolder.empty() && ImGui::Selectable(FolderLabel(g_customFolder, relocate::VolumeOf(g_customFolder)).c_str(), g_chosen == g_customFolder))
                g_chosen = g_customFolder;
            ImGui::EndCombo();
        }
        if (Button(WithIcon(kIcoFolder, T("Outra pasta...", "Another folder...")).c_str(), ImVec2(220 * g_dpi, 0)))
        {
            fs::path folder;
            if (relocate::PickFolder(g_hwnd, folder))
            {
                bool same = relocate::SameFolder(folder, here);
                g_chosen = same ? fs::path() : folder;
                g_customFolder = g_chosen;
            }
        }
    }

    void Fail(const char* what, const std::string& error)
    {
        g_message = what + error;
        g_messageError = true;
    }

    bool UpdateInProgress()
    {
        update::State s = update::Get().state;
        return s == update::State::Installing || s == update::State::Installed;
    }

    // Nothing installed here yet: continue in the chosen folder (with the ISO, if one was picked).
    void ContinueInFolder(const fs::path& iso)
    {
        std::string error;
        std::wstring args = iso.empty() ? std::wstring(L"--page home") : L"--install-iso \"" + iso.wstring() + L"\"";
        uint64_t need = relocate::HasInstall(g_chosen) ? 0 : relocate::kInstallBytes;
        if (UpdateInProgress())
            Fail(T("Espere o launcher terminar de se atualizar.", "Wait for the launcher to finish updating."), "");
        else if (relocate::Prepare(g_chosen, need, error) && relocate::CopyLauncher(g_chosen, error) && relocate::StartAt(g_chosen, args, error))
            PostQuitMessage(0);
        else
            Fail(T("Não foi possível instalar nessa pasta: ", "Could not install in that folder: "), error);
    }

    // Already installed: copy everything to another disk.
    void MoveCard()
    {
        relocate::Progress& job = relocate::Job();
        BeginCard("move", kAmber);
        CardTitle(kIcoDisk, T("Levar o jogo para outro disco", "Take the game to another disk"), kAmber);
        if (job.state == 1)
        {
            uint64_t done = job.done, total = job.total;
            char overlay[64];
            if (total)
                snprintf(overlay, sizeof(overlay), "%llu / %llu MB", (unsigned long long)(done >> 20), (unsigned long long)(total >> 20));
            else
                snprintf(overlay, sizeof(overlay), "%s", T("Contando os arquivos...", "Counting files..."));
            ImGui::TextColored(kMuted, "%s%s", T("Copiando para ", "Copying to "), Narrow(job.target.wstring()).c_str());
            ImGui::ProgressBar(total ? float(double(done) / double(total)) : 0.0f, ImVec2(-1, 34 * g_dpi), overlay);
            std::string current;
            {
                std::lock_guard lock(job.mutex);
                current = job.current;
            }
            ImGui::TextColored(kMuted, "%s", current.c_str());
            if (Button(T("Cancelar", "Cancel"), ImVec2(180 * g_dpi, 0)))
                job.cancel = true;
            EndCard();
            return;
        }
        Paragraph(T("Copia o jogo, os saves e o que já foi compilado para a pasta escolhida, e o launcher passa a abrir de lá. A pasta "
                    "antiga não é apagada.",
                    "Copies the game, your saves and what is already compiled to the chosen folder, and the launcher opens from there. "
                    "The old folder is not deleted."),
                  kMuted);
        FolderChoice();
        bool taken = !g_chosen.empty() && relocate::HasInstall(g_chosen);
        if (taken)
            Paragraph(T("Essa pasta já tem uma instalação do jogo. Escolha outra.", "That folder already has an install of the game. Choose another one."), kRedText);
        bool can = !g_chosen.empty() && !taken && !FilesBusy() && !Building() && !UpdateInProgress() && !CloudBusy();
        if (Button(WithIcon(kIcoDisk, T("Copiar para lá", "Copy there")).c_str(), ImVec2(260 * g_dpi, 48 * g_dpi), true, can))
        {
            std::string error;
            if (GameRunning())
                Fail(T("Feche o jogo antes de copiar.", "Close the game before copying."), "");
            else if (relocate::Prepare(g_chosen, 0, error))
                relocate::CopyAsync(g_root, g_chosen), g_message.clear();
            else
                Fail(T("Não foi possível usar essa pasta: ", "Could not use that folder: "), error);
        }
        Paragraph(T("As ferramentas de compilação (Visual Studio etc.) continuam no disco do Windows. A próxima atualização que mexer no jogo "
                    "recompila tudo uma vez (15 a 40 minutos).",
                    "The build tools (Visual Studio etc.) stay on the Windows disk. The next update that changes the game rebuilds everything "
                    "once (15 to 40 minutes)."),
                  kMuted);
        EndCard();
    }

    // Every frame: the copy ended, reopen the launcher in the new folder.
    void TickMove()
    {
        relocate::Progress& job = relocate::Job();
        int state = job.state;
        if (state != 2 && state != 3)
            return;
        std::string error;
        {
            std::lock_guard lock(job.mutex);
            error = job.error;
        }
        job.state = 0;
        if (state == 2)
        {
            std::wstring old = ExeDir().wstring();
            if (!old.empty() && old.back() == L'\\')
                old += L'.'; // "C:\" would escape the closing quote
            if (relocate::StartAt(job.target, L"--moved-from \"" + old + L"\"", error))
                PostQuitMessage(0);
            else
                Fail(T("Tudo foi copiado, mas o launcher não abriu na pasta nova: ", "Everything was copied, but the launcher did not open in the new folder: "), error);
        }
        else if (error == "cancelled")
        {
            g_message = T("Cópia cancelada: nada mudou.", "Copy cancelled: nothing changed.");
            g_messageError = false;
        }
        else
            Fail(T("A cópia falhou e nada mudou: ", "The copy failed and nothing changed: "), error);
    }

    // Home, after the copy: the old files are the player's to delete.
    void MovedCard()
    {
        if (g_movedFrom.empty())
            return;
        BeginCard("moved", kOk);
        CardTitle(kIcoCheck, T("O jogo agora está nesta pasta", "The game is now in this folder"), kOk);
        ImGui::TextColored(kMuted, "%s", Narrow(ExeDir().wstring()).c_str());
        std::string text = std::string(T("A cópia antiga continua em ", "The old copy is still in ")) + Narrow(g_movedFrom.wstring()) +
                           T(". Depois de abrir o jogo e conferir o seu save aqui, você pode liberar espaço apagando de lá as pastas game, source, "
                             "shaders_pc, cache, logs e userdata.",
                             ". After opening the game and checking your save here, you can free space by deleting the folders game, source, "
                             "shaders_pc, cache, logs and userdata from there.");
        Paragraph(text.c_str(), kMuted);
        if (Button(WithIcon(kIcoFolder, T("Abrir a pasta antiga", "Open the old folder")).c_str(), ImVec2(260 * g_dpi, 0)))
            OpenFolder(g_movedFrom);
        ImGui::SameLine();
        if (Button("OK", ImVec2(100 * g_dpi, 0)))
            g_movedFrom.clear();
        EndCard();
    }

    void PageInstall()
    {
        int state = g_install ? g_install->state.load() : 0;
        if (state == 2)
        {
            g_install.reset();
            CheckInstall();
            g_message = g_gamePresent ? T("Jogo instalado! Volte ao início e clique em JOGAR.", "Game installed! Go back home and press PLAY.")
                                      : T("Arquivos do jogo instalados! Agora clique em \"RECOMPILAR O JOGO\".",
                                          "Game files installed! Now press \"BUILD THE GAME\".");
            g_messageError = false;
            g_page = Page::Home;
            return;
        }
        if (state == 3)
        {
            std::string error = g_install->error;
            g_install.reset();
            if (error != "cancelled")
            {
                g_message = std::string(T("Não foi possível instalar: ", "Install failed: ")) + error;
                g_messageError = true;
            }
            state = 0;
        }
        bool repo = !update::RepoRoot().empty(), installed = relocate::HasInstall(ExeDir()) || !g_root.empty();
        bool temp = InTempFolder(InstallRoot()) && (g_chosen.empty() || installed);
        if (temp)
            TempFolderWarning();
        bool there = false; // the chosen folder already has the game
        bool full = false;  // not enough space there
        if (!installed && !repo && state != 1)
        {
            BeginCard("where", kRed);
            CardTitle(kIcoDisk, T("Onde instalar", "Where to install"), kRedText);
            Paragraph(T("O jogo, os saves e a compilação ficam nessa pasta (cerca de 6 GB). As ferramentas de compilação (~8 GB) vão sempre "
                        "para o disco do Windows.",
                        "The game, your saves and the compiled files stay in that folder (about 6 GB). The build tools (~8 GB) always go to "
                        "the Windows disk."),
                      kMuted);
            FolderChoice();
            there = !g_chosen.empty() && relocate::HasInstall(g_chosen);
            if (there)
            {
                Paragraph(T("O jogo já está instalado nessa pasta.", "The game is already installed in that folder."), kOk);
                if (Button(T("Abrir o launcher de lá", "Open the launcher there"), ImVec2(260 * g_dpi, 48 * g_dpi), true))
                    ContinueInFolder({});
            }
            else if (relocate::VolumeOf(g_chosen.empty() ? ExeDir() : g_chosen).freeBytes < relocate::kInstallBytes)
            {
                full = true;
                Paragraph(T("Esse disco não tem espaço livre suficiente (são necessários 6 GB). Escolha outro.",
                            "That disk does not have enough free space (it takes 6 GB). Choose another one."),
                          kRedText);
            }
            EndCard();
        }
        BeginCard("iso", kRed);
        CardTitle(kIcoInstall, T("Sua cópia do jogo (ISO)", "Your copy of the game (ISO)"), kRedText);
        Paragraph(T("O Project Vestroia usa a SUA cópia de Bakugan: Battle Brawlers (Xbox 360, versão americana). "
                    "Escolha o arquivo .iso do jogo: os arquivos (~3,2 GB) são extraídos para a pasta da instalação.",
                    "Project Vestroia uses YOUR copy of Bakugan: Battle Brawlers (Xbox 360, USA version). "
                    "Pick the game's .iso file: its files (~3.2 GB) are extracted into the install folder."),
                  kMuted);
        ImGui::Spacing();
        if (state == 1)
        {
            uint64_t done = g_install->progress.done, total = std::max<uint64_t>(g_install->progress.total, 1);
            char overlay[64];
            snprintf(overlay, sizeof(overlay), "%llu / %llu MB", (unsigned long long)(done >> 20), (unsigned long long)(total >> 20));
            ImGui::ProgressBar(float(double(done) / double(total)), ImVec2(-1, 34 * g_dpi), overlay);
            std::string current;
            {
                std::lock_guard lock(g_install->progress.mutex);
                current = g_install->progress.current;
            }
            ImGui::TextColored(kMuted, "%s", current.c_str());
            if (Button(T("Cancelar", "Cancel"), ImVec2(180 * g_dpi, 0)))
                g_install->progress.cancel = true;
        }
        else
        {
            if (Button(WithIcon(kIcoInstall, T("Escolher a ISO...", "Choose the ISO...")).c_str(), ImVec2(260 * g_dpi, 52 * g_dpi), true,
                       !temp && !there && !full && !relocate::Running() && !Building()))
            {
                fs::path iso;
                if (PickIso(iso))
                {
                    if (g_chosen.empty() || installed)
                        StartInstall(iso);
                    else
                        ContinueInFolder(iso);
                }
            }
            if (!g_root.empty())
            {
                ImGui::Spacing();
                Paragraph(T("O jogo já está instalado; instalar de novo substitui a pasta \"game\" (os saves não são apagados).",
                            "The game is already installed; installing again replaces the \"game\" folder (saves are kept)."), kMuted);
            }
        }
        EndCard();
        if (installed && !repo && state != 1 && !recomp::Active()) // RecompLauncher moves its games itself
            MoveCard();
    }

    bool OptionsVideo()
    {
        bool changed = false;
        BeginCard("display");
        CardTitle(kIcoDisplay, T("Tela", "Display"), kRedText);
        changed |= ImGui::Checkbox(T("Tela cheia", "Fullscreen"), &g_settings.fullscreen);
        ImGui::SameLine(0, 40 * g_dpi);
        changed |= ImGui::Checkbox(T("VSync (sincronia vertical)", "VSync"), &g_settings.vsync);
        const float scales[] = { 1.0f, 1.25f, 1.5f, 2.0f };
        const char* scaleNames[] = { "1280x720 (1x)", "1600x900 (1.25x)", "1920x1080 (1.5x)", "2560x1440 (2x)" };
        int scale = 0;
        for (int i = 0; i < 4; i++)
            if (std::abs(g_settings.windowScale - scales[i]) < 0.01f)
                scale = i;
        ImGui::SetNextItemWidth(320 * g_dpi);
        if (ImGui::Combo(T("Tamanho da janela", "Window size"), &scale, scaleNames, 4))
        {
            g_settings.windowScale = scales[scale];
            changed = true;
        }
        {
            // Frame rate: the game runs at 30; 60 and 120 redraw in-between frames (120: with VSync, up to the display).
            const char* fpsNames[] = { T("30 (original)", "30 (original)"), T("60 (quadros do meio redesenhados)", "60 (in-between frames redrawn)"),
                                       T("120 (precisa de tela de 120 Hz)", "120 (needs a 120 Hz display)") };
            int item = g_settings.fpsTarget >= 120 ? 2 : g_settings.fpsTarget >= 60 ? 1 : 0;
            ImGui::SetNextItemWidth(320 * g_dpi);
            if (ImGui::Combo(T("Quadros por segundo (o jogo roda a 30)", "Frames per second (the game runs at 30)"), &item, fpsNames, 3))
            {
                g_settings.fpsTarget = item == 2 ? 120 : item == 1 ? 60 : 30;
                changed = true;
            }
        }
        changed |= ImGui::Checkbox(T("Mostrar contador de FPS no jogo (F3 liga/desliga)", "Show the FPS counter in game (F3 toggles)"), &g_settings.fpsCounter);
        changed |= ImGui::Checkbox(T("Cartas em HD (da pasta \"hd\", ao lado da pasta do jogo)", "HD cards (from the \"hd\" folder, next to the game folder)"),
                                   &g_settings.hdTextures);
        EndCard();
        BeginCard("quality");
        CardTitle(kIcoSettings, T("Qualidade gráfica", "Graphics quality"), kRedText);
        {
            // Quality presets: set resolution, scaling, anti-aliasing and filtering together; touching one of
            // those options afterwards makes it "Custom".
            const char* presetNames[] = { vestroia::GraphicsPresetName(0), vestroia::GraphicsPresetName(1), vestroia::GraphicsPresetName(2),
                                          vestroia::GraphicsPresetName(3), vestroia::GraphicsPresetName(4) };
            int item = std::clamp(g_settings.preset, 0, 4);
            ImGui::SetNextItemWidth(320 * g_dpi);
            if (ImGui::Combo(T("Qualidade gráfica", "Graphics quality"), &item, presetNames, 5))
            {
                vestroia::ApplyGraphicsPreset(g_settings, item);
                changed = true;
            }
            ImGui::TextDisabled("%s", T("Baixo/Médio: como o console. Alto: 1080p interno. Ultra: 1440p interno (placa de vídeo forte).",
                                        "Low/Medium: console resolution. High: 1080p inside. Ultra: 1440p inside (strong graphics card)."));
        }
        bool custom = false;
        const char* scalerNames[] = { T("Bilinear (simples)", "Bilinear (plain)"), T("AMD FSR 1 (mais nítido)", "AMD FSR 1 (sharper)") };
        ImGui::SetNextItemWidth(320 * g_dpi);
        custom |= ImGui::Combo(T("Escala da imagem para a tela", "Image scaling to the screen"), &g_settings.upscaler, scalerNames, 2);
        if (g_settings.upscaler == 1)
        {
            ImGui::SetNextItemWidth(320 * g_dpi);
            custom |= ImGui::SliderInt(T("Nitidez (FSR)", "Sharpness (FSR)"), &g_settings.sharpness, 0, 100, "%d%%");
        }
        {
            const char* scaleNames[] = { T("1x (720p, como o console)", "1x (720p, as the console)"), "1,5x (1080p)", "2x (1440p)",
                                         T("3x (4K, placa de vídeo forte)", "3x (4K, strong graphics card)"),
                                         T("4x (5K, placa de vídeo muito forte)", "4x (5K, very strong graphics card)") };
            const int scalePercents[] = { 100, 150, 200, 300, 400 };
            int item = 0;
            while (item < 4 && scalePercents[item] < g_settings.renderScale)
                item++;
            ImGui::SetNextItemWidth(320 * g_dpi);
            if (ImGui::Combo(T("Resolução interna (o jogo desenhado em mais pixels)", "Internal resolution (the game drawn with more pixels)"), &item, scaleNames, 5))
            {
                g_settings.renderScale = scalePercents[item];
                custom = true;
            }
        }
        {
            const char* anisoNames[] = { T("Desligado", "Off"), "2x", "4x", "8x", "16x" };
            const int anisoLevels[] = { 1, 2, 4, 8, 16 };
            int item = 0;
            while (item < 4 && anisoLevels[item] < g_settings.anisotropy)
                item++;
            ImGui::SetNextItemWidth(320 * g_dpi);
            if (ImGui::Combo(T("Filtro anisotrópico (texturas nítidas ao longe)", "Anisotropic filtering (sharp distant textures)"), &item, anisoNames, 5))
            {
                g_settings.anisotropy = anisoLevels[item];
                custom = true;
            }
        }
        {
            const char* aaNames[] = { T("Desligado", "Off"), T("FXAA (mais leve)", "FXAA (lighter)"), T("SMAA (melhor qualidade)", "SMAA (best quality)") };
            int item = std::clamp(g_settings.aa, 0, 2);
            ImGui::SetNextItemWidth(320 * g_dpi);
            if (ImGui::Combo(T("Anti-aliasing da cena 3D (a interface continua nítida)", "3D scene anti-aliasing (the HUD stays sharp)"), &item, aaNames, 3))
            {
                g_settings.aa = item;
                custom = true;
            }
        }
        if (custom)
        {
            g_settings.preset = 4;
            changed = true;
        }
        EndCard();
        return changed;
    }

    bool g_openKeyboard = false; // --page keyboard: that tab first
    bool g_openAudio = false;    // --page audio: that tab first

    bool OptionsAudioControls()
    {
        bool changed = false;
        BeginCard("audio");
        CardTitle(kIcoVolume, T("Áudio", "Audio"), kRedText);
        ImGui::SetNextItemWidth(320 * g_dpi);
        changed |= ImGui::SliderInt(T("Volume", "Volume"), &g_settings.volume, 0, 100, "%d%%");
        changed |= ImGui::Checkbox(T("Áudio acompanha o FPS (sem cortes quando o jogo fica lento)", "Audio follows the frame rate (no gaps when the game slows down)"),
                                   &g_settings.followFps);
        std::error_code ec;
        static const bool subtitles = fs::is_directory(g_root / "subtitles", ec); // they are not always there
        if (subtitles)
        {
            const char* sizes[] = { T("Desligadas", "Off"), T("Pequenas", "Small"), T("Médias", "Medium"), T("Grandes", "Large") };
            ImGui::SetNextItemWidth(320 * g_dpi);
            changed |= ImGui::Combo(T("Legendas da história (abertura e cutscenes)", "Story subtitles (opening and cutscenes)"), &g_settings.subtitles, sizes, 4);
        }
        EndCard();
        BeginCard("controls");
        CardTitle(kIcoPad, T("Controles", "Controllers"), kRedText);
        const char* iconNames[] = { T("Automático (pelo que estiver em uso)", "Automatic (what is in use)"), "Xbox (A B X Y)", "PlayStation",
                                    T("Teclado e mouse (no jogo)", "Keyboard and mouse (in the game)") };
        ImGui::SetNextItemWidth(320 * g_dpi);
        changed |= ImGui::Combo(T("Ícones dos botões (launcher e jogo)", "Button icons (launcher and game)"), &g_settings.icons, iconNames, 4);
        {
            bool ps = PsIcons();
            float r = 13 * g_dpi;
            ImGui::TextColored(kMuted, "%s", T("Agora:", "Now:"));
            ImGui::SameLine();
            const glyph::Button order[] = { glyph::Button::South, glyph::Button::East, glyph::Button::West, glyph::Button::North };
            for (glyph::Button b : order)
            {
                glyph::Hint(b, "", ps, r, g_fontBold);
                ImGui::SameLine(0, 4 * g_dpi);
            }
            glyph::Hint(glyph::Button::Start, "", ps, r, g_fontBold);
        }
        if (ImGui::Checkbox(T("Todos os controles comandam o jogador 1 (recomendado)", "Every controller drives player 1 (recommended)"),
                            &g_settings.mergePads))
        {
            pad::Start(g_settings.mergePads);
            changed = true;
        }
        Paragraph(T("Controles de PS4 (DualShock 4) e PS5 (DualSense) funcionam direto, por USB ou Bluetooth - não precisa de DS4Windows. "
                    "Se você usa DS4Windows ou Steam Input, deixe a opção acima ligada para não ter comando duplo.",
                    "PS4 (DualShock 4) and PS5 (DualSense) controllers work directly over USB or Bluetooth - no DS4Windows needed. "
                    "If you use DS4Windows or Steam Input, keep the option above on to avoid double input."), kMuted);
        EndCard();
        return changed;
    }

    // Saved by itself ([input] and [keys]); a game that is open has its own copy of the page in the pause menu.
    void OptionsKeyboard()
    {
        static keys::Options options;
        static keys::Bindings bindings;
        static inputui::KeyList list;
        static int lastFrame = -2;
        if (lastFrame != ImGui::GetFrameCount() - 1) // just opened: the game may have changed them
        {
            options = keys::LoadOptions();
            bindings = keys::Load();
            list.Cancel();
        }
        lastFrame = ImGui::GetFrameCount();
        inputui::Style st;
        st.ink = kInk, st.muted = kMuted, st.ok = kOk, st.red = kRed;
        st.bold = g_fontBold;
        st.scale = g_dpi;
        bool changed = false;
        BeginCard("keyboard");
        CardTitle(kIcoKeyboard, T("Teclado e mouse", "Keyboard and mouse"), kRedText);
        changed |= inputui::General(options, 320 * g_dpi, st);
        EndCard();
        BeginCard("games");
        CardTitle(kIcoPlay, T("Minigames e guiar: teclado ou mouse", "Minigames and steering: keyboard or mouse"), kRedText);
        ImGui::BeginDisabled(!options.enabled);
        changed |= inputui::Games(options, bindings, st);
        ImGui::EndDisabled();
        EndCard();
        BeginCard("keys");
        CardTitle(kIcoSettings, T("Teclas", "Keys"), kRedText);
        Paragraph(T("Clique numa tecla da lista e aperte a nova (vale botão do mouse). Esc desiste.",
                    "Click a key in the list and press the new one (mouse buttons too). Esc gives up."), kMuted);
        changed |= list.Draw(bindings, st);
        if (!list.Note().empty())
            Paragraph(list.Note().c_str(), kAmber);
        ImGui::Spacing();
        if (Button(T("Restaurar padrão", "Restore the defaults"), ImVec2(260 * g_dpi, 44 * g_dpi)))
        {
            list.Cancel();
            bindings = keys::Defaults();
            changed = true;
        }
        EndCard();
        if (changed)
        {
            keys::SaveOptions(options);
            keys::Save(bindings);
        }
    }

    bool OptionsLauncher()
    {
        bool changed = false;
        BeginCard("general");
        CardTitle(kIcoSettings, T("Geral", "General"), kRedText);
        const char* languages[] = { T("Automático (idioma do Windows)", "Automatic (Windows language)"), "Português (Brasil)", "English" };
        ImGui::SetNextItemWidth(320 * g_dpi);
        changed |= ImGui::Combo(T("Idioma", "Language"), &g_settings.language, languages, 3);
        const char* themes[] = { T("Automático (tema do Windows)", "Automatic (Windows theme)"), T("Claro", "Light"), T("Escuro", "Dark") };
        ImGui::SetNextItemWidth(320 * g_dpi);
        if (ImGui::Combo(T("Tema (launcher e menu do jogo)", "Theme (launcher and in-game menu)"), &g_settings.theme, themes, 3))
            changed = g_themeChanged = true;
        changed |= ImGui::Checkbox(T("Fechar o launcher ao abrir o jogo", "Close the launcher when the game starts"), &g_settings.closeOnPlay);
        if (recomp::Active())
        {
            EndCard();
            BeginCard("updates");
            CardTitle(kIcoSync, T("Atualizações", "Updates"), kRedText);
            ImGui::TextColored(kMuted, "%s%s", T("Versão: ", "Version: "), BuildLabel().c_str());
            Paragraph(T("O RecompLauncher mantém o Project Vestroia atualizado: cada versão nova chega por ele, e o jogo é compilado de novo antes de abrir.",
                        "RecompLauncher keeps Project Vestroia up to date: every new version comes through it, and the game is built again before it starts."),
                      kMuted);
            EndCard();
            BeginCard("gamebuild");
            CardTitle(kIcoBuild, T("Jogo compilado neste PC", "Game compiled on this PC"), kRedText);
            GameBuildStatus();
            EndCard();
            return changed;
        }
        if (ImGui::Checkbox(T("Procurar atualizações automaticamente (ao abrir e a cada 15 min)", "Check for updates automatically (at start and every 15 min)"),
                            &g_settings.checkUpdates))
        {
            changed = true;
            if (g_settings.checkUpdates)
                update::CheckAsync();
        }
        changed |= ImGui::Checkbox(T("Instalar atualizações sozinho (com o jogo fechado)", "Install updates by itself (while the game is closed)"),
                                   &g_settings.autoUpdate);
        EndCard();
        BeginCard("updates");
        CardTitle(kIcoSync, T("Atualizações", "Updates"), kRedText);
        UpdateStatus();
        EndCard();
        BeginCard("gamebuild");
        CardTitle(kIcoBuild, T("Jogo compilado neste PC", "Game compiled on this PC"), kRedText);
        GameBuildStatus();
        EndCard();
        return changed;
    }

    void PageOptions()
    {
        bool changed = false;
        if (ImGui::BeginTabBar("options"))
        {
            if (ImGui::BeginTabItem(WithIcon(kIcoSettings, T("Vídeo", "Video")).c_str()))
            {
                ImGui::Spacing();
                changed |= OptionsVideo();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(WithIcon(kIcoPad, T("Áudio e controles", "Audio and controllers")).c_str(), nullptr,
                                    std::exchange(g_openAudio, false) ? ImGuiTabItemFlags_SetSelected : 0))
            {
                ImGui::Spacing();
                changed |= OptionsAudioControls();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(WithIcon(kIcoKeyboard, T("Teclado e mouse", "Keyboard and mouse")).c_str(), nullptr,
                                    std::exchange(g_openKeyboard, false) ? ImGuiTabItemFlags_SetSelected : 0))
            {
                ImGui::Spacing();
                OptionsKeyboard();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(WithIcon(kIcoSync, T("Launcher e atualizações", "Launcher and updates")).c_str()))
            {
                ImGui::Spacing();
                changed |= OptionsLauncher();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        if (changed)
            SaveSettings(g_settings);
        Paragraph(T("As opções são salvas na hora e valem na próxima vez que o jogo abrir (as de vídeo também mudam no menu de pausa).",
                    "Options are saved right away and apply the next time the game starts (video ones can also be changed in the pause menu)."),
                  kMuted);
    }

    // The list comes from the copy of the game's resource written by Bakugan.exe (achievements.h); progress is read
    // again when the file changes, so the page follows a game that is running.
    void PageAchievements()
    {
        namespace va = vestroia::achievements;
        static va::Catalog catalog;
        static va::Unlocked unlocked;
        static va::Icons icons;
        static fs::file_time_type stamp;
        static uint64_t lastCheck = 0;
        static int filter = 0;
        const fs::path userdata = (g_root.empty() ? InstallRoot() : g_root) / "userdata";
        if (!lastCheck || GetTickCount64() - lastCheck > 1000)
        {
            bool first = !lastCheck;
            lastCheck = GetTickCount64();
            if (catalog.items.empty() && va::LoadCatalog(userdata, catalog))
                icons.Create(va::BuildAtlas(catalog));
            std::error_code ec;
            fs::file_time_type now = fs::last_write_time(va::UnlockedPath(userdata), ec);
            if (ec)
                now = {};
            if (first || now != stamp)
                stamp = now, unlocked = va::LoadUnlocked(userdata);
        }
        if (catalog.items.empty())
        {
            BeginCard("none", kAmber);
            CardTitle(kIcoStar, T("Abra o jogo uma vez para carregar as conquistas", "Start the game once to load the achievements"), kAmber);
            Paragraph(T("A lista, os textos e os ícones vêm da sua cópia do jogo. Depois da primeira abertura eles aparecem aqui.",
                        "The list, texts and icons come from your own copy of the game. They show up here after the first start."), kMuted);
            EndCard();
            return;
        }
        va::UiStyle st;
        st.ink = kInk, st.muted = kMuted, st.ok = kOk, st.red = kRed;
        st.track = ImGui::GetStyleColorVec4(ImGuiCol_Button);
        st.line = kCardBorder;
        st.rowHover = ImGui::GetStyleColorVec4(ImGuiCol_FrameBgHovered);
        st.bold = g_fontBold;
        st.scale = g_dpi;
        BeginCard("summary");
        va::DrawSummary(catalog, unlocked, st);
        EndCard();
        va::DrawFilter(filter, catalog, unlocked, st, 0);

        // The list scrolls by itself between the filter and the options.
        static int shown = 0;
        float options = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y;
        float height = std::max(ImGui::GetContentRegionAvail().y - options, 220 * g_dpi);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kCard);
        ImGui::PushStyleColor(ImGuiCol_Border, kCardBorder);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(1, 1));
        ImGui::BeginChild("list", ImVec2(0, height), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
        if (shown != filter)
            shown = filter, ImGui::SetScrollY(0);
        va::DrawList(catalog, unlocked, icons, filter, va::ResolveLanguage(g_settings.achievementLanguage), st);
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);

        bool changed = false;
        ImGui::SetNextItemWidth(230 * g_dpi);
        if (ImGui::BeginCombo(T("Idioma das conquistas", "Achievement language"), va::LanguageName(g_settings.achievementLanguage)))
        {
            for (int i = 0; i <= va::kLanguages; i++)
                if (ImGui::Selectable(va::LanguageName(i), i == g_settings.achievementLanguage))
                    g_settings.achievementLanguage = i, changed = true;
            ImGui::EndCombo();
        }
        ImGui::SameLine(0, 28 * g_dpi);
        changed |= ImGui::Checkbox(T("Avisar no jogo", "Notice in the game"), &g_settings.achievementPopup);
        if (changed)
            SaveSettings(g_settings);
    }

    char g_reportText[4096] = {};
    bool g_reportSaves = false;
    fs::path g_lastReport;

    // ---- Mods (common/mods.h, docs/MODDING.md) ----
    // The folders of mods\, which are on and in what order (settings.ini [mods] active). The game reads it when it starts.
    void PageMods()
    {
        namespace vm = vestroia::mods;
        const fs::path root = g_root.empty() ? InstallRoot() : g_root;
        static std::vector<vm::Mod> all;
        static uint64_t listedAt = 0;
        static bool running = false;
        bool reload = false;
        if (!listedAt || GetTickCount64() - listedAt > 2000)
        {
            listedAt = GetTickCount64();
            all = vm::List(root);
            running = GameRunning();
        }

        BeginCard("modsabout");
        CardTitle(kIcoMods, T("Mods", "Mods"));
        Paragraph(T("Cada mod é uma pasta dentro de mods\\. Ele troca arquivos, textos ou imagens do jogo enquanto o jogo roda, "
                    "sem mudar a sua instalação. Desligou, voltou ao original.",
                    "Each mod is a folder inside mods\\. It replaces files, texts or pictures of the game while the game runs, "
                    "without changing your install. Turn it off and the original is back."), kMuted);
        ImGui::TextColored(kMuted, "%s", Narrow(vm::Folder(root).wstring()).c_str());
        ImGui::Spacing();
        if (Button(T("Abrir a pasta mods", "Open the mods folder"), ImVec2(230 * g_dpi, 0), true))
            OpenFolder(vm::Folder(root));
        ImGui::SameLine();
        if (Button(T("Atualizar a lista", "Refresh the list"), ImVec2(200 * g_dpi, 0)))
            reload = true;
        EndCard();

        if (running)
        {
            BeginCard("modsrunning", kAmber);
            CardTitle(kIcoWarning, T("O jogo está aberto", "The game is running"), kAmber);
            Paragraph(T("Feche o jogo para ligar, desligar ou reordenar mods: ele lê a lista só quando abre.",
                        "Close the game to turn mods on or off or reorder them: it reads the list only when it starts."), kMuted);
            EndCard();
        }

        if (all.empty())
        {
            BeginCard("modsnone");
            CardTitle(kIcoFolder, T("Nenhum mod instalado", "No mods installed"));
            Paragraph(T("Coloque a pasta do mod dentro de mods\\ (com o mod.ini e as pastas files\\, texts\\ ou hd\\) e clique em "
                        "\"Atualizar a lista\". Como fazer um mod: docs\\MODDING.md.",
                        "Put the mod's folder inside mods\\ (with its mod.ini and its files\\, texts\\ or hd\\ folders) and press "
                        "\"Refresh the list\". How to make a mod: docs\\MODDING.md."), kMuted);
            EndCard();
            if (reload)
                listedAt = 0;
            return;
        }

        // Active ones first, in their order (the last one wins), then the others by name.
        std::vector<std::wstring>& active = g_settings.mods;
        bool changed = false;
        std::vector<const vm::Mod*> rows;
        for (const std::wstring& folder : active)
            for (const vm::Mod& m : all)
                if (_wcsicmp(m.folder.c_str(), folder.c_str()) == 0)
                    rows.push_back(&m);
        for (const vm::Mod& m : all)
            if (std::find_if(active.begin(), active.end(), [&](const std::wstring& f) { return _wcsicmp(f.c_str(), m.folder.c_str()) == 0; }) == active.end())
                rows.push_back(&m);

        BeginCard("modslist");
        CardTitle(kIcoMods, T("Mods instalados", "Installed mods"));
        if (active.size() > 1)
            Paragraph(T("Quando dois mods trocam o mesmo arquivo, vale o que está mais abaixo entre os ligados.",
                        "When two mods replace the same file, the one lower down among those turned on wins."), kMuted);
        ImGui::BeginDisabled(running);
        for (size_t r = 0; r < rows.size(); r++)
        {
            const vm::Mod& m = *rows[r];
            ImGui::PushID(Narrow(m.folder).c_str());
            const auto it = std::find_if(active.begin(), active.end(), [&](const std::wstring& f) { return _wcsicmp(f.c_str(), m.folder.c_str()) == 0; });
            bool on = it != active.end();
            ImGui::Separator();
            if (ImGui::Checkbox("##on", &on))
            {
                if (on)
                    active.push_back(m.folder);
                else
                    active.erase(it);
                changed = true;
            }
            ImGui::SameLine();
            ImGui::PushFont(g_fontBold, 0.0f);
            ImGui::TextUnformatted(m.name.c_str());
            ImGui::PopFont();
            if (!m.version.empty() || !m.author.empty())
            {
                ImGui::SameLine();
                std::string by = m.version.empty() ? "" : "v" + m.version;
                if (!m.author.empty())
                    by += (by.empty() ? "" : "  ") + std::string(T("por ", "by ")) + m.author;
                ImGui::TextColored(kMuted, "%s", by.c_str());
            }
            if (!changed && it != active.end() && active.size() > 1)
            {
                // Order among the active ones.
                const size_t at = size_t(it - active.begin());
                ImGui::SameLine(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - 2 * 70 * g_dpi - ImGui::GetStyle().ItemSpacing.x);
                ImGui::BeginDisabled(at == 0);
                if (ImGui::Button(T("Subir", "Up"), ImVec2(70 * g_dpi, 0)))
                    std::swap(active[at], active[at - 1]), changed = true;
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::BeginDisabled(at + 1 == active.size());
                if (!changed && ImGui::Button(T("Descer", "Down"), ImVec2(70 * g_dpi, 0)))
                    std::swap(active[at], active[at + 1]), changed = true;
                ImGui::EndDisabled();
            }
            if (!m.description.empty())
                Paragraph(m.description.c_str(), kMuted);
            auto count = [](size_t n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); };
            std::string what = count(m.files.size(), T("arquivo", "file"), T("arquivos", "files")) + ", " +
                               count(m.texts.size(), T("arquivo de textos", "text file"), T("arquivos de textos", "text files")) + ", " +
                               count(size_t(m.pictures), T("imagem HD", "HD picture"), T("imagens HD", "HD pictures"));
            if (m.files.empty() && m.texts.empty() && m.pictures == 0)
                what += T("  (pasta sem files\\, texts\\ nem hd\\?)", "  (no files\\, texts\\ or hd\\ folder?)");
            ImGui::TextColored(kMuted, "%s", what.c_str());
            ImGui::PopID();
            if (changed)
                break; // the rows point into a list that just changed order
        }
        ImGui::EndDisabled();
        EndCard();

        // Files that more than one active mod replaces.
        const auto conflicts = vm::Conflicts(vm::Active(root, active));
        if (!conflicts.empty())
        {
            BeginCard("modsconflicts", kAmber);
            CardTitle(kIcoWarning, T("Mods trocando o mesmo arquivo", "Mods replacing the same file"), kAmber);
            size_t shown = std::min<size_t>(conflicts.size(), 8);
            for (size_t i = 0; i < shown; i++)
            {
                const auto& c = conflicts[i];
                std::string line = c.file + "  -  " + T("vale: ", "wins: ") + c.mods.back();
                ImGui::Bullet();
                ImGui::SameLine();
                ImGui::TextWrapped("%s", line.c_str());
            }
            if (conflicts.size() > shown)
                ImGui::TextColored(kMuted, T("... e mais %d", "... and %d more"), int(conflicts.size() - shown));
            EndCard();
        }

        if (changed)
        {
            SaveSettings(g_settings);
            g_message = T("Mods salvos: valem na próxima vez que o jogo abrir.", "Mods saved: they apply the next time the game starts.");
            g_messageError = false;
        }
        if (reload)
            listedAt = 0;
    }

    void PageReport()
    {
        BeginCard("report", kRed);
        CardTitle(kIcoBug, T("O que aconteceu?", "What happened?"), kRedText);
        Paragraph(T("Descreva o que aconteceu: o que você estava fazendo (modo história? qual batalha? menu?), o que deu errado e se acontece de novo. "
                    "Dica: no jogo, aperte F12 na hora do problema para marcar o momento no log.",
                    "Describe what happened: what you were doing (story mode? which battle? a menu?), what went wrong and whether it happens again. "
                    "Tip: in game, press F12 when it happens to mark the moment in the log."));
        ImGui::InputTextMultiline("##desc", g_reportText, sizeof(g_reportText), ImVec2(-1, 180 * g_dpi));
        ImGui::Checkbox(T("Incluir meus saves (para problemas de save)", "Include my saves (for save problems)"), &g_reportSaves);
        ImGui::Spacing();
        if (Button(T("Gerar relatório", "Create report"), ImVec2(260 * g_dpi, 52 * g_dpi), true))
        {
            fs::path root = g_root.empty() ? InstallRoot() : g_root;
            ReportResult r = BuildReport(root, g_reportText, g_reportSaves);
            if (r.error.empty())
            {
                g_lastReport = r.zip;
                g_message = std::string(T("Relatório criado na Área de Trabalho: ", "Report created on the Desktop: ")) + Narrow(r.zip.filename().wstring());
                g_messageError = false;
            }
            else
            {
                g_message = std::string(T("Não foi possível criar o relatório: ", "Could not create the report: ")) + r.error;
                g_messageError = true;
            }
        }
        if (!g_lastReport.empty())
        {
            ImGui::SameLine();
            if (Button(T("Mostrar o arquivo", "Show the file"), ImVec2(220 * g_dpi, 52 * g_dpi)))
            {
                std::wstring args = L"/select,\"" + g_lastReport.wstring() + L"\"";
                ShellExecuteW(g_hwnd, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
            }
            Paragraph(T("Envie esse .zip para o desenvolvedor junto com a descrição.", "Send that .zip to the developer."), kMuted);
        }
        EndCard();
    }

    bool g_focusSidebar = false; // move the focus to the open page's entry
    bool g_focusPage = false;    // ... or to the first item of the page

    // Dark sidebar: logo, pages, then folders and quit at the bottom, launcher version last.
    void Sidebar(float width)
    {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kSideBg);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * g_dpi, 18 * g_dpi));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8 * g_dpi, 4 * g_dpi));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
        ImGui::BeginChild("side", ImVec2(width, 0), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        float inner = ImGui::GetContentRegionAvail().x;
        float itemH = 44 * g_dpi, smallH = 38 * g_dpi;
        // Line, 3 small entries, gap, version line.
        float bottom = 3 * smallH + 6 * ImGui::GetStyle().ItemSpacing.y + 14 * g_dpi + ImGui::GetTextLineHeight();
        if (g_logo)
        {
            // Logo sized to leave room for the pages and the bottom block.
            // The logo has a white background: it sits on a white rounded panel.
            float pad = 10 * g_dpi;
            float room = ImGui::GetContentRegionAvail().y - bottom - 6 * itemH - 44 * g_dpi - 2 * pad;
            float h = std::clamp(room, 90 * g_dpi, (inner - 2 * pad) * g_logoSize.y / g_logoSize.x);
            float w = h * g_logoSize.x / g_logoSize.y;
            ImVec2 p = ImGui::GetCursorScreenPos();
            float x0 = p.x + (inner - w) / 2 - pad;
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x0, p.y), ImVec2(x0 + w + 2 * pad, p.y + h + 2 * pad), IM_COL32(255, 255, 255, 255), 14 * g_dpi);
            ImGui::SetCursorPos(ImVec2(ImGui::GetCursorPosX() + (inner - w) / 2, ImGui::GetCursorPosY() + pad));
            ImGui::Image(ImTextureRef(ImTextureID(g_logo.Get())), ImVec2(w, h));
            ImGui::Dummy(ImVec2(0, pad));
        }
        ImGui::Dummy(ImVec2(0, 14 * g_dpi));
        bool installed = !g_root.empty();
        auto page = [&](const char* icon, const char* label, Page p) {
            bool pressed = NavItem(icon, label, g_page == p, itemH);
            if (g_focusSidebar && g_page == p)
            {
                g_focusSidebar = false;
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(true);
            }
            if (pressed)
                g_page = p, g_message.clear();
        };
        page(kIcoHome, T("Início", "Home"), Page::Home);
        page(kIcoStar, T("Conquistas", "Achievements"), Page::Achievements);
        page(kIcoMods, T("Mods", "Mods"), Page::Mods);
        page(kIcoCloud, T("Nuvem", "Cloud"), Page::Cloud);
        page(kIcoInstall, installed ? T("Reinstalar jogo", "Reinstall game") : T("Instalar jogo", "Install game"), Page::Install);
        page(kIcoSettings, T("Opções", "Options"), Page::Options);
        page(kIcoBug, T("Relatar problema", "Report a problem"), Page::Report);
        float y = ImGui::GetWindowHeight() - ImGui::GetStyle().WindowPadding.y - bottom;
        if (ImGui::GetCursorPosY() < y)
            ImGui::SetCursorPosY(y);
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + inner, p.y), Col(kSideHover), 1.0f);
        ImGui::Dummy(ImVec2(0, 8 * g_dpi));
        fs::path root = installed ? g_root : InstallRoot();
        if (NavItem(kIcoSave, T("Pasta de saves", "Saves folder"), false, smallH))
            OpenFolder(root / "userdata");
        if (NavItem(kIcoLog, T("Pasta de logs", "Logs folder"), false, smallH))
            OpenFolder(root / "logs");
        if (NavItem(kIcoQuit, T("Sair", "Quit"), false, smallH))
            PostQuitMessage(0);
        ImGui::Dummy(ImVec2(0, 6 * g_dpi));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 18 * g_dpi);
        std::string commit = BuildCommit();
        ImGui::TextColored(kSideMuted, "Launcher %s", commit.size() >= 7 ? commit.substr(0, 7).c_str() : "?");
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor();
    }

    // Last status message as a card at the top of the page.
    void MessageCard()
    {
        if (g_message.empty())
            return;
        ImVec4 color = g_messageError ? kRedText : kOk;
        BeginCard("message", color);
        if (g_hasIcons)
        {
            ImGui::TextColored(color, "%s", g_messageError ? kIcoWarning : kIcoCheck);
            ImGui::SameLine(0, 10 * g_dpi);
        }
        ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x - 40 * g_dpi + ImGui::GetCursorPosX());
        ImGui::TextUnformatted(g_message.c_str());
        ImGui::PopTextWrapPos();
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - 28 * g_dpi);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        if (ImGui::Button("x##close", ImVec2(28 * g_dpi, 0)))
            g_message.clear();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        EndCard();
    }

    // Controller button hints (circle/B goes back home, START/OPTIONS plays).
    void PadHints()
    {
        float r = 12 * g_dpi;
        bool ps = PsIcons();
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        glyph::Hint(glyph::Button::South, T("Selecionar", "Select"), ps, r, g_fontBold);
        ImGui::SameLine(0, 24 * g_dpi);
        glyph::Hint(glyph::Button::East, T("Voltar", "Back"), ps, r, g_fontBold);
        if (CanPlay())
        {
            ImGui::SameLine(0, 24 * g_dpi);
            glyph::Hint(glyph::Button::Start, T("Jogar", "Play"), ps, r, g_fontBold);
        }
        ImGui::PopStyleColor();
    }

    // Bottom bar: PLAY with what the game is ready for (Home), controller hints on every page.
    void Footer(float height)
    {
        if (height <= 0)
            return;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kCard);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(32 * g_dpi, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
        ImGui::BeginChild("footer", ImVec2(0, height), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar);
        ImVec2 p = ImGui::GetWindowPos();
        ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + ImGui::GetWindowWidth(), p.y), Col(kCardBorder), 1.0f);
        if (g_page == Page::Home)
        {
            float bh = 56 * g_dpi;
            ImGui::SetCursorPosY((height - bh) / 2);
            ImGui::PushFont(g_fontBold, 24.0f);
            if (g_playUntil)
            {
                // Same place as PLAY: the second click of a double click must not skip the sync.
                bool ready = GetTickCount64() + kPlayWaitMs >= g_playUntil + 1500;
                if (Button(T("JOGAR SEM ESPERAR", "PLAY WITHOUT WAITING"), ImVec2(300 * g_dpi, bh), true, ready) && ready)
                    g_playUntil = 1; // TickCloud: time is up
            }
            else if (Button(WithIcon(kIcoPlay, T("JOGAR", "PLAY")).c_str(), ImVec2(240 * g_dpi, bh), true, CanPlay()))
                Play();
            ImGui::PopFont();
            ImGui::SameLine(0, 22 * g_dpi);
            const char* line1;
            ImVec4 color = kMuted;
            if (g_playUntil)
                line1 = T("Buscando o save no Google Drive...", "Getting the save from Google Drive..."), color = kAmber;
            else if (Building())
                line1 = T("Recompilando o jogo...", "Building the game..."), color = kAmber;
            else if (g_version == Version::Missing)
                line1 = T("Instale o jogo para jogar", "Install the game to play");
            else if (!g_gamePresent)
                line1 = T("Falta compilar o jogo", "The game still needs to be compiled");
            else if (CanPlay())
                line1 = T("Pronto para jogar", "Ready to play"), color = kOk;
            else
                line1 = T("Verificando...", "Checking...");
            float textH = ImGui::GetTextLineHeightWithSpacing() * 2;
            ImGui::SetCursorPosY((height - textH) / 2);
            ImGui::BeginGroup();
            ImGui::PushFont(g_fontBold, 0.0f);
            ImGui::TextColored(color, "%s", line1);
            ImGui::PopFont();
            ImGui::TextColored(kMuted, "%s", T("Controle: START/OPTIONS também abre o jogo.", "Controller: START/OPTIONS also starts the game."));
            ImGui::EndGroup();
        }
        if (g_padConnected)
        {
            if (g_page == Page::Home)
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 24 * g_dpi, ImGui::GetWindowWidth() - 380 * g_dpi));
            ImGui::SetCursorPosY((height - 2 * 12 * g_dpi) / 2);
            PadHints();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }

    void Frame()
    {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, kPageBg);
        ImGui::Begin("Project Vestroia", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                                   ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImGui::PopStyleColor();
        // Up / down stays in the column that has the focus (ImGui would jump between the sidebar and the page to the
        // nearest item); left / right changes column.
        ImGuiContext& nav = *ImGui::GetCurrentContext();
        bool vertical = nav.NavMoveSubmitted && (nav.NavMoveDir == ImGuiDir_Up || nav.NavMoveDir == ImGuiDir_Down);
        bool inSidebar = nav.NavWindow && strstr(nav.NavWindow->Name, "/side_");
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, vertical && !inSidebar);
        Sidebar(290 * g_dpi);
        ImGui::PopItemFlag();
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, vertical && inSidebar);
        ImGui::SameLine(0, 0);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kPageBg);
        ImGui::BeginChild("page", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(3); // the pages use the normal spacing
        bool installed = !g_root.empty();
        switch (g_page)
        {
        case Page::Home:
            PageHeader(T("Bem-vindo, Guerreiro Bakugan!", "Welcome, Brawler!"),
                       T("Bakugan: Battle Brawlers (Xbox 360) rodando nativo no PC.", "Bakugan: Battle Brawlers (Xbox 360) running natively on PC."));
            break;
        case Page::Achievements:
            PageHeader(T("Conquistas", "Achievements"), T("Os objetivos do jogo que você já cumpriu e os que faltam.", "The goals of the game you have met and the ones still missing."));
            break;
        case Page::Mods:
            PageHeader(T("Mods", "Mods"), T("Liga, desliga e ordena os mods da pasta mods\\.", "Turn on, turn off and order the mods in the mods\\ folder."));
            break;
        case Page::Cloud:
            PageHeader(T("Nuvem", "Cloud"), T("Seus saves e conquistas no seu Google Drive.", "Your saves and achievements in your Google Drive."));
            break;
        case Page::Install:
            PageHeader(installed ? T("Reinstalar o jogo", "Reinstall the game") : T("Instalar o jogo", "Install the game"),
                       T("A partir da sua própria cópia do jogo (ISO, versão americana).", "From your own copy of the game (ISO, USA version)."));
            break;
        case Page::Options:
            PageHeader(T("Opções", "Options"), T("Vídeo, áudio, controles e atualizações.", "Video, audio, controllers and updates."));
            break;
        case Page::Report:
            PageHeader(T("Relatar um problema", "Report a problem"),
                       T("Gera um .zip com o log e as informações do PC para enviar ao desenvolvedor.",
                         "Creates a .zip with the log and PC details to send to the developer."));
            break;
        }
        float footer = g_page == Page::Home ? 88 * g_dpi : g_padConnected ? 56 * g_dpi : 0.0f;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(32 * g_dpi, 20 * g_dpi));
        ImGui::BeginChild("content", ImVec2(0, -footer), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
        ImGui::PopStyleVar();
        if (g_focusPage)
        {
            g_focusPage = false;
            ImGui::FocusWindow(ImGui::GetCurrentWindow());
            ImGui::NavInitWindow(ImGui::GetCurrentWindow(), true);
            ImGui::SetNavCursorVisible(true);
        }
        MessageCard();
        switch (g_page)
        {
        case Page::Home: PageHome(); break;
        case Page::Achievements: PageAchievements(); break;
        case Page::Mods: PageMods(); break;
        case Page::Cloud: PageCloud(); break;
        case Page::Install: PageInstall(); break;
        case Page::Options: PageOptions(); break;
        case Page::Report: PageReport(); break;
        }
        ImGui::EndChild();
        Footer(footer);
        ImGui::EndChild();
        ImGui::PopItemFlag();
        // Left / right with nothing on that row: change column anyway.
        if (nav.NavMoveSubmitted && !nav.NavMoveResultLocal.ID && !nav.NavMoveResultOther.ID && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
        {
            g_focusSidebar = nav.NavMoveDir == ImGuiDir_Left && !inSidebar;
            g_focusPage = nav.NavMoveDir == ImGuiDir_Right && inSidebar;
        }
        ImGui::End();
        bool installed2 = CanPlay();
        bool busy = FilesBusy();
        if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) && !busy)
        {
            if (g_padBack && g_page != Page::Home)
                g_page = Page::Home, g_message.clear();
            else if (g_padStart && installed2)
                Play();
        }
    }

    LRESULT WINAPI WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (keys::CaptureMessage(msg, wp, lp)) // "press the new key"
            return 0;
        if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp))
            return true;
        switch (msg)
        {
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED)
            {
                g_resizeWidth = LOWORD(lp);
                g_resizeHeight = HIWORD(lp);
            }
            return 0;
        case WM_GETMINMAXINFO:
        {
            auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
            mm->ptMinTrackSize = { LONG(900 * g_dpi), LONG(600 * g_dpi) };
            return 0;
        }
        case WM_SYSCOMMAND:
            if ((wp & 0xfff0) == SC_KEYMENU)
                return 0;
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 4 && std::wstring(argv[1]) == L"--extract-iso")
    {
        std::string error;
        bool ok = ExtractIso(argv[2], argv[3], nullptr, error);
        if (!ok)
            MessageBoxW(nullptr, Widen(error).c_str(), L"Project Vestroia", MB_OK | MB_ICONERROR);
        return ok ? 0 : 1;
    }
    if (argc >= 4 && std::wstring(argv[1]) == L"--report")
    {
        bool saves = argc >= 5 && std::wstring(argv[4]) == L"--saves";
        fs::path root = FindGameRoot();
        ReportResult r = BuildReport(root.empty() ? ExeDir() : root, Narrow(argv[3]), saves);
        if (FILE* f = _wfopen(argv[2], L"wb"))
        {
            fprintf(f, "%s\n%d\n%s\n", Narrow(r.zip.wstring()).c_str(), r.files, r.error.c_str());
            fclose(f);
        }
        return r.error.empty() ? 0 : 1;
    }
    if (int code = 0; cloud::CommandLine(argc, argv, code)) // helper after the game, tests
        return code;
    if (int code = 0; recomp::CommandLine(argc, argv, code)) // RecompLauncher: --prepare (setup step), --play
        return code;
    // After a self-update: wait for the old launcher, delete its .old file; never auto-install the same
    // commit twice (if the downloaded exe were not that commit, this would loop).
    g_autoUpdateSkipped = update::Startup(argc, argv);
    g_mainLauncher = update::MainLauncher();
    // The install was taken to another disk: this old launcher opens that one.
    {
        bool direct = false;
        for (int i = 1; i < argc; ++i)
            direct |= std::wstring(argv[i]) == L"--install-iso" || std::wstring(argv[i]) == L"--moved-from";
        if (!direct && update::RepoRoot().empty() && !recomp::Active() && relocate::ForwardToMoved())
            return 0;
    }
    // Single instance: bring the existing launcher to the front (not for a test run with its own settings).
    CreateMutexW(nullptr, TRUE, L"ProjectVestroiaLauncher");
    if (GetLastError() == ERROR_ALREADY_EXISTS && !_wgetenv(L"BAKUGAN_SETTINGS"))
    {
        if (HWND other = FindWindowW(L"ProjectVestroia", nullptr))
            SetForegroundWindow(other);
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ImGui_ImplWin32_EnableDpiAwareness();
    POINT origin = { 0, 0 };
    g_dpi = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY));

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_VESTROIA));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"ProjectVestroia";
    RegisterClassExW(&wc);
    int w = int(1120 * g_dpi), h = int(700 * g_dpi);
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Project Vestroia", WS_OVERLAPPEDWINDOW, work.left + (work.right - work.left - w) / 2,
                             work.top + (work.bottom - work.top - h) / 2, w, h, nullptr, nullptr, instance, nullptr);
    if (!g_hwnd || !CreateDevice(g_hwnd))
    {
        MessageBoxW(nullptr, T(L"Não foi possível iniciar o Direct3D.", L"Could not start Direct3D."), L"Project Vestroia", MB_OK | MB_ICONERROR);
        return 1;
    }
    ShowWindow(g_hwnd, SW_SHOWDEFAULT);
    UpdateWindow(g_hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    wchar_t windows[MAX_PATH];
    GetWindowsDirectoryW(windows, MAX_PATH);
    fs::path fonts = fs::path(windows) / "Fonts";
    std::error_code ec;
    if (fs::exists(fonts / "segoeui.ttf", ec))
        g_fontBody = io.Fonts->AddFontFromFileTTF(Narrow((fonts / "segoeui.ttf").wstring()).c_str(), 20.0f);
    if (fs::exists(fonts / "seguibl.ttf", ec))
        g_fontBold = io.Fonts->AddFontFromFileTTF(Narrow((fonts / "seguibl.ttf").wstring()).c_str(), 20.0f);
    else if (fs::exists(fonts / "segoeuib.ttf", ec))
        g_fontBold = io.Fonts->AddFontFromFileTTF(Narrow((fonts / "segoeuib.ttf").wstring()).c_str(), 20.0f);
    if (!g_fontBody)
        g_fontBody = io.Fonts->AddFontDefault();
    if (!g_fontBold)
        g_fontBold = g_fontBody;
    // Icons: Segoe Fluent Icons (Windows 11) or Segoe MDL2 Assets (Windows 10), merged into both fonts.
    for (const wchar_t* name : { L"SegoeIcons.ttf", L"segmdl2.ttf" })
        if (fs::exists(fonts / name, ec))
        {
            std::string path = Narrow((fonts / name).wstring());
            for (ImFont* target : { g_fontBody, g_fontBold })
            {
                if (target == g_fontBold && g_fontBold == g_fontBody)
                    break;
                ImFontConfig cfg;
                cfg.MergeMode = true;
                cfg.DstFont = target;
                cfg.GlyphOffset = ImVec2(0, 3);
                io.Fonts->AddFontFromFileTTF(path.c_str(), 20.0f, &cfg);
            }
            g_hasIcons = true;
            break;
        }
    g_settings = LoadSettings();
    ApplyTheme();
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_device.Get(), g_context.Get());
    LoadLogo();

    pad::Start(g_settings.mergePads);
    CheckInstall();
    if (g_root.empty())
        g_page = Page::Install;
    // --page <home|achievements|cloud|install|options|keyboard|report>: open on a given page (screenshots/tests).
    for (int i = 1; i + 1 < argc; ++i)
        if (std::wstring(argv[i]) == L"--page")
        {
            std::wstring p = argv[i + 1];
            g_openKeyboard = p == L"keyboard";
            g_openAudio = p == L"audio";
            g_page = p == L"achievements" ? Page::Achievements : p == L"mods" ? Page::Mods : p == L"cloud" ? Page::Cloud : p == L"install" ? Page::Install : p == L"options" || p == L"keyboard" || p == L"audio" ? Page::Options : p == L"report" ? Page::Report : Page::Home;
        }
        else if (std::wstring(argv[i]) == L"--moved-from")
            g_movedFrom = argv[i + 1], g_page = Page::Home;
        else if (std::wstring(argv[i]) == L"--install-iso")
            StartInstall(argv[i + 1]), g_page = Page::Install;
    if (cloud::Auto())
        StartSync();

    bool done = false;
    while (!done)
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done)
            break;
        if (g_resizeWidth && g_resizeHeight)
        {
            g_rtv.Reset();
            g_swapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeWidth = g_resizeHeight = 0;
            CreateRenderTarget();
        }
        // Package self-update done: start the new launcher (it waits for this one) and quit.
        if (update::Get().state == update::State::Installed)
        {
            static bool restarted = false;
            if (!restarted && !CloudBusy())
            {
                restarted = true;
                if (update::Restart())
                    PostQuitMessage(0);
                else
                {
                    g_message = T("Launcher atualizado - abra de novo para usar a versão nova.", "Launcher updated - open it again to use the new version.");
                    g_messageError = false;
                }
            }
        }
        TickTheme(g_themeChanged);
        g_themeChanged = false;
        TickMove();
        TickCloud();
        TickPlan();
        // Under RecompLauncher it installs every release itself (recomp.h): no check, no self-update, no automatic rebuild.
        if (g_settings.checkUpdates && !recomp::Active())
        {
            update::Status u = update::Get();
            if (u.state == update::State::Idle || (u.state != update::State::Checking && GetTickCount64() - u.finishedAt > kUpdateEveryMs))
                update::CheckAsync();
            // Announce once per new remote commit, whatever page is open.
            static std::string announced;
            if (u.state == update::State::Available && u.remote != announced)
            {
                announced = u.remote;
                if (g_page != Page::Home)
                {
                    g_message = T("Nova versão do Project Vestroia disponível - veja em Início.", "A new Project Vestroia version is available - see Home.");
                    g_messageError = false;
                }
            }
            // Automatic install: source checkout (pull + build) or package (download the new launcher).
            // Never from a launcher outside build\: update.ps1 rebuilds build\, so this one would stay old and update again.
            bool wantAuto = g_settings.autoUpdate && g_mainLauncher.empty() && u.state == update::State::Available && u.remote != g_autoUpdateSkipped &&
                            (!update::RepoRoot().empty() || !u.sha256.empty()) && !Building() && !FilesBusy() && !CloudBusy();
            // The launcher updated itself: rebuild the game for that commit (after the launcher is current).
            bool wantRebuild = g_settings.autoUpdate && g_mainLauncher.empty() && !wantAuto && u.state != update::State::Available && u.state != update::State::Installing &&
                               u.state != update::State::Installed && GameOutdated() && PlanSettled() && BuildCommit() != g_rebuildSkipped &&
                               !Building() && !FilesBusy() && !CloudBusy();
            static uint64_t lastGameCheck = 0;
            static bool gameRunning = false;
            if ((wantAuto || wantRebuild) && GetTickCount64() - lastGameCheck > 2000)
            {
                lastGameCheck = GetTickCount64();
                gameRunning = GameRunning();
            }
            if (!wantAuto || gameRunning)
                g_autoUpdateAt = 0;
            else if (!g_autoUpdateAt)
            {
                g_autoUpdateAt = GetTickCount64() + kAutoUpdateDelayMs;
                g_page = Page::Home;
            }
            else if (GetTickCount64() >= g_autoUpdateAt)
            {
                g_autoUpdateAt = 0;
                g_autoUpdateSkipped = u.remote; // if it fails to start, do not loop
                DoUpdate();
            }
            if (!wantRebuild || gameRunning)
                g_rebuildAt = 0;
            else if (!g_rebuildAt)
            {
                g_rebuildAt = GetTickCount64() + kAutoUpdateDelayMs;
                g_page = Page::Home;
            }
            else if (GetTickCount64() >= g_rebuildAt)
                StartRebuild();
        }
        // Game build finished (rebuild.h): pick up the new Bakugan.exe.
        {
            static rebuild::State last = rebuild::State::Idle;
            int code = 0;
            rebuild::State now = rebuild::Poll(&code);
            if (last == rebuild::State::Running && now != last)
            {
                CheckInstall();
                if (now == rebuild::State::Done)
                {
                    g_message = T("Jogo recompilado! Clique em JOGAR.", "Game built! Press PLAY.");
                    g_messageError = false;
                }
                else
                {
                    g_message = std::string(T("A recompilação falhou (código ", "The build failed (code ")) + std::to_string(code) +
                                T("). Veja a mensagem na janela do PowerShell; \"Relatar problema\" ajuda a enviar os detalhes.",
                                  "). See the message in the PowerShell window; \"Report a problem\" helps send the details.");
                    g_messageError = true;
                }
                g_page = Page::Home;
            }
            last = now;
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        FeedGamepad();
        ImGui::NewFrame();
        Frame();
        ImGui::Render();
        const float clear[4] = { kPageBg.x, kPageBg.y, kPageBg.z, 1 };
        ID3D11RenderTargetView* rtv = g_rtv.Get();
        g_context->OMSetRenderTargets(1, &rtv, nullptr);
        g_context->ClearRenderTargetView(rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        // Behind another window Present comes back at once instead of waiting for the screen: the loop would take a
        // whole processor core.
        static ULONGLONG s_shown = 0;
        const bool hidden = g_swapChain->Present(1, 0) == DXGI_STATUS_OCCLUDED || IsIconic(g_hwnd);
        if (hidden || GetTickCount64() - s_shown < 5)
            MsgWaitForMultipleObjectsEx(0, nullptr, hidden ? 100 : 12, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        s_shown = GetTickCount64();
    }
    if (g_install && g_install->state == 1)
    {
        g_install->progress.cancel = true;
        while (g_install->state == 1)
            Sleep(20);
    }
    if (cloud::Get().working) // a save being replaced is finished first
    {
        ShowWindow(g_hwnd, SW_HIDE);
        cloud::Cancel();
        for (int i = 0; i < 100 && cloud::Get().working; i++)
            Sleep(50);
    }
    if (relocate::Running()) // stops and removes the partial copy
    {
        ShowWindow(g_hwnd, SW_HIDE);
        relocate::Job().cancel = true;
        while (relocate::Running())
            Sleep(20);
    }
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    return 0;
}
