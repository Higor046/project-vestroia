// Project Vestroia shared code: language, layout, SHA-256, settings.ini.
#include "vestroia.h"
#include "mods.h"

#include <algorithm>
#include <cwctype>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#pragma comment(lib, "bcrypt.lib")

namespace vestroia
{
    namespace
    {
        int s_language = -1; // -1: not read yet
    }

    bool Portuguese()
    {
        static const bool systemPt = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE ||
                                     PRIMARYLANGID(LANGIDFROMLCID(GetUserDefaultLCID())) == LANG_PORTUGUESE;
        if (s_language < 0)
            s_language = int(GetPrivateProfileIntW(L"general", L"language", 0, SettingsPath().c_str()));
        return s_language == 1 || (s_language != 2 && systemPt);
    }

    void SetLanguage(int language) { s_language = language; }

    std::wstring Widen(const std::string& s)
    {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
        std::wstring w(size_t(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
        return w;
    }

    std::string Narrow(const std::wstring& w)
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(size_t(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
        return s;
    }

    fs::path ExeDir()
    {
        wchar_t buf[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
        return fs::path(std::wstring(buf, n)).parent_path();
    }

    bool InTempFolder(const fs::path& dir)
    {
        auto lower = [](std::wstring s) {
            for (wchar_t& c : s)
                c = wchar_t(towlower(c));
            if (!s.empty() && s.back() != L'\\')
                s += L'\\';
            return s;
        };
        std::wstring path = lower(fs::path(dir).make_preferred().wstring());
        if (path.find(L"\\scoped_dir") != std::wstring::npos || path.find(L"\\windows\\systemtemp\\") != std::wstring::npos ||
            path.find(L"\\appdata\\local\\temp\\") != std::wstring::npos || path.find(L"\\inetcache\\") != std::wstring::npos)
            return true;
        wchar_t temp[MAX_PATH + 1];
        DWORD n = GetTempPathW(MAX_PATH + 1, temp);
        if (n > 0 && n <= MAX_PATH)
        {
            wchar_t longTemp[MAX_PATH];
            DWORD m = GetLongPathNameW(temp, longTemp, MAX_PATH);
            std::wstring t = lower(m > 0 && m < MAX_PATH ? std::wstring(longTemp, m) : std::wstring(temp, n));
            if (path.rfind(t, 0) == 0)
                return true;
        }
        return false;
    }

    fs::path FindGameRoot()
    {
        std::error_code ec;
        for (const fs::path& candidate : { fs::current_path(ec), ExeDir(), ExeDir().parent_path() })
            if (!candidate.empty() && fs::exists(candidate / "game" / "default.xex", ec))
                return fs::absolute(candidate, ec);
        return {};
    }

    std::string Sha256File(const fs::path& path)
    {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return {};
        BCRYPT_ALG_HANDLE alg = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        std::string hex;
        if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
            BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0)))
        {
            std::vector<uint8_t> buffer(1u << 20);
            DWORD got = 0;
            while (ReadFile(h, buffer.data(), DWORD(buffer.size()), &got, nullptr) && got)
                BCryptHashData(hash, buffer.data(), got, 0);
            uint8_t digest[32];
            if (BCRYPT_SUCCESS(BCryptFinishHash(hash, digest, sizeof(digest), 0)))
            {
                static const char* digits = "0123456789ABCDEF";
                for (uint8_t v : digest)
                {
                    hex += digits[v >> 4];
                    hex += digits[v & 15];
                }
            }
        }
        if (hash)
            BCryptDestroyHash(hash);
        if (alg)
            BCryptCloseAlgorithmProvider(alg, 0);
        CloseHandle(h);
        return hex;
    }

    fs::path SettingsPath()
    {
        static const fs::path path = [] {
            const wchar_t* other = _wgetenv(L"BAKUGAN_SETTINGS"); // tests: leaves the player's own file alone
            return other && *other ? fs::path(other) : ExeDir() / "settings.ini";
        }();
        return path;
    }

    Settings LoadSettings()
    {
        Settings s;
        std::wstring ini = SettingsPath().wstring();
        auto get = [&](const wchar_t* section, const wchar_t* key, int def) { return int(GetPrivateProfileIntW(section, key, def, ini.c_str())); };
        s.fullscreen = get(L"display", L"fullscreen", s.fullscreen) != 0;
        s.vsync = get(L"display", L"vsync", s.vsync) != 0;
        wchar_t scale[32] = {};
        GetPrivateProfileStringW(L"display", L"window_scale", L"1.0", scale, 32, ini.c_str());
        s.windowScale = std::clamp(float(_wtof(scale)), 0.5f, 3.0f);
        s.volume = std::clamp(get(L"audio", L"volume", s.volume), 0, 100);
        s.followFps = get(L"audio", L"follow_fps", s.followFps) != 0;
        s.closeOnPlay = get(L"launcher", L"close_on_play", s.closeOnPlay) != 0;
        s.checkUpdates = get(L"launcher", L"check_updates", s.checkUpdates) != 0;
        s.autoUpdate = get(L"launcher", L"auto_update", s.autoUpdate) != 0;
        s.icons = std::clamp(get(L"input", L"icons", s.icons), 0, 3);
        s.mergePads = get(L"input", L"merge_pads", s.mergePads) != 0;
        s.language = std::clamp(get(L"general", L"language", 0), 0, 2);
        s.theme = std::clamp(get(L"general", L"theme", s.theme), 0, 2);
        s.upscaler = std::clamp(get(L"graphics", L"upscaler", s.upscaler), 0, 1);
        s.sharpness = std::clamp(get(L"graphics", L"sharpness", s.sharpness), 0, 100);
        s.aa = std::clamp(get(L"graphics", L"aa", s.aa), 0, 2);
        s.anisotropy = std::clamp(get(L"graphics", L"anisotropy", s.anisotropy), 1, 16);
        s.renderScale = std::clamp(get(L"graphics", L"render_scale", s.renderScale), 100, 400);
        // fps_target (30/60/120); older settings only have fps60 (on/off).
        int fps = get(L"graphics", L"fps_target", 0);
        if (!fps)
            fps = get(L"graphics", L"fps60", 0) ? 60 : 30;
        s.fpsTarget = fps >= 120 ? 120 : fps >= 60 ? 60 : 30;
        s.preset = std::clamp(get(L"graphics", L"preset", s.preset), 0, 4);
        s.fpsCounter = get(L"graphics", L"fps_counter", s.fpsCounter) != 0;
        s.hdTextures = get(L"graphics", L"hd_textures", s.hdTextures) != 0;
        s.achievementLanguage = std::clamp(get(L"game", L"achievement_language", s.achievementLanguage), 0, 6);
        s.subtitles = std::clamp(get(L"game", L"subtitles", s.subtitles), 0, 3);
        s.achievementPopup = get(L"game", L"achievement_popup", s.achievementPopup) != 0;
        std::wstring active(8192, L'\0');
        active.resize(GetPrivateProfileStringW(L"mods", L"active", L"", active.data(), DWORD(active.size()), ini.c_str()));
        s.mods = mods::SplitActive(active);
        SetLanguage(s.language);
        return s;
    }

    bool DarkTheme(int theme)
    {
        if (theme != 0)
            return theme == 2;
        DWORD light = 1, size = sizeof(light);
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                     RRF_RT_REG_DWORD, nullptr, &light, &size);
        return light == 0;
    }

    void ApplyGraphicsPreset(Settings& s, int preset)
    {
        s.preset = std::clamp(preset, 0, 4);
        struct P { int upscaler, sharpness, aa, anisotropy, renderScale; };
        static const P kPresets[4] = {
            { 0, 60, 0, 1, 100 },  // low: console picture, cheapest filters
            { 1, 60, 1, 4, 100 },  // medium: FSR 1, FXAA, 4x anisotropic
            { 1, 60, 2, 8, 150 },  // high: 1.5x internal (1080p), SMAA, 8x
            { 1, 60, 2, 16, 200 }, // ultra: 2x internal (1440p), SMAA, 16x
        };
        if (s.preset == 4)
            return;
        const P& p = kPresets[s.preset];
        s.upscaler = p.upscaler;
        s.sharpness = p.sharpness;
        s.aa = p.aa;
        s.anisotropy = p.anisotropy;
        s.renderScale = p.renderScale;
    }

    const char* GraphicsPresetName(int preset)
    {
        switch (preset)
        {
        case 0: return T("Baixo", "Low");
        case 1: return T("Médio", "Medium");
        case 2: return T("Alto", "High");
        case 3: return T("Ultra", "Ultra");
        default: return T("Personalizado", "Custom");
        }
    }

    void SaveSettings(const Settings& s)
    {
        std::wstring ini = SettingsPath().wstring();
        auto put = [&](const wchar_t* section, const wchar_t* key, const std::wstring& value) {
            WritePrivateProfileStringW(section, key, value.c_str(), ini.c_str());
        };
        wchar_t scale[32];
        swprintf(scale, 32, L"%.2f", s.windowScale);
        put(L"display", L"fullscreen", s.fullscreen ? L"1" : L"0");
        put(L"display", L"vsync", s.vsync ? L"1" : L"0");
        put(L"display", L"window_scale", scale);
        put(L"audio", L"volume", std::to_wstring(s.volume));
        put(L"audio", L"follow_fps", s.followFps ? L"1" : L"0");
        put(L"launcher", L"close_on_play", s.closeOnPlay ? L"1" : L"0");
        put(L"launcher", L"check_updates", s.checkUpdates ? L"1" : L"0");
        put(L"launcher", L"auto_update", s.autoUpdate ? L"1" : L"0");
        put(L"input", L"icons", std::to_wstring(s.icons));
        put(L"input", L"merge_pads", s.mergePads ? L"1" : L"0");
        put(L"general", L"language", std::to_wstring(s.language));
        put(L"general", L"theme", std::to_wstring(s.theme));
        put(L"graphics", L"upscaler", std::to_wstring(s.upscaler));
        put(L"graphics", L"sharpness", std::to_wstring(s.sharpness));
        put(L"graphics", L"aa", std::to_wstring(s.aa));
        put(L"graphics", L"anisotropy", std::to_wstring(s.anisotropy));
        put(L"graphics", L"render_scale", std::to_wstring(s.renderScale));
        put(L"graphics", L"fps_target", std::to_wstring(s.fpsTarget).c_str());
        put(L"graphics", L"fps60", s.fpsTarget > 30 ? L"1" : L"0"); // for older versions
        put(L"graphics", L"preset", std::to_wstring(s.preset));
        put(L"graphics", L"fps_counter", s.fpsCounter ? L"1" : L"0");
        put(L"graphics", L"hd_textures", s.hdTextures ? L"1" : L"0");
        put(L"game", L"achievement_language", std::to_wstring(s.achievementLanguage));
        put(L"game", L"subtitles", std::to_wstring(s.subtitles));
        put(L"game", L"achievement_popup", s.achievementPopup ? L"1" : L"0");
        put(L"mods", L"active", mods::JoinActive(s.mods));
        SetLanguage(s.language);
    }
}
