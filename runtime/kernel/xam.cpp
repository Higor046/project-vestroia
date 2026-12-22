// XAM imports: users, input (host pads via vestroia::pad), content (saves), system UI, notifications, misc.
#include "game_achievements.h"
#include "objects.h"
#include "text_prompt.h"
#include "thread.h"
#include "../loader.h"
#include "../memory.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <string>
#include <map>
#include <thread>
#include <vector>
#include <filesystem>
#include <mutex>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <Xinput.h>
#include "gamepad.h"
#include "../input/kbm.h"
#include "../gpu/pause_menu.h"

#pragma comment(lib, "xinput.lib")

namespace fs = std::filesystem;
using namespace rt;

namespace rt
{
    extern fs::path g_userRoot;
    void MountDevice(const std::string& name, const fs::path& hostDir);

    constexpr uint64_t kLocalXuid = 0xE000000012345678ull;

    // XOVERLAPPED: 0x0 InternalLow (result), 0x4 InternalHigh (length), 0x8 InternalContext,
    //              0xC hEvent, 0x10 pCompletionRoutine, 0x14 dwCompletionContext, 0x18 dwExtendedError
    // Completes an async XAM call immediately. Returns the value the API should return.
    static uint32_t CompleteOverlapped(uint32_t overlapped, uint32_t result, uint32_t length = 0)
    {
        if (!overlapped)
            return result;
        w32(overlapped + 0x0, result);
        w32(overlapped + 0x4, length);
        w32(overlapped + 0x18, result);
        if (uint32_t ev = r32(overlapped + 0xC))
            if (uint32_t h = HandleToHeader(ev))
                SetEvent(h);
        return ERROR_IO_PENDING;
    }

    // ---- notifications ----
    struct NotifyListener : KernelObject
    {
        const char* TypeName() const override { return "notify"; }
        uint64_t mask = 0;
        std::mutex mutex;
        std::deque<std::pair<uint32_t, uint32_t>> queue;
        ~NotifyListener() override { if (header) FreeSystem(header); }
    };
    std::mutex s_listenersMutex;
    std::vector<std::weak_ptr<NotifyListener>> s_listeners;

    // Queues a notification on every listener whose mask covers its area (id >> 25: 0 = system).
    void BroadcastNotification(uint32_t id, uint32_t param)
    {
        uint64_t areaBit = 1ull << ((id >> 25) & 0x3F);
        std::lock_guard lock(s_listenersMutex);
        for (auto it = s_listeners.begin(); it != s_listeners.end();)
        {
            auto l = it->lock();
            if (!l)
            {
                it = s_listeners.erase(it);
                continue;
            }
            if (l->mask & areaBit)
            {
                std::lock_guard ll(l->mutex);
                l->queue.push_back({ id, param });
                SetEvent(l->header);
            }
            ++it;
        }
    }

    // A system UI (keyboard, device selector, message box...) opened and closed at once: titles
    // track XN_SYS_UI and refuse to open another UI until they see it close.
    void SystemUiShown()
    {
        BroadcastNotification(0x00000009, 1); // XN_SYS_UI opened
        BroadcastNotification(0x00000009, 0); // XN_SYS_UI closed
    }

    static uint32_t TitleId()
    {
        uint32_t exec = FindXexHeaderField(g_module.xexHeader, 0x00018002);
        return exec ? r32(exec + 0xC) : 0;
    }
}

// ---------------------------------------------------------------------------
// Users
// ---------------------------------------------------------------------------
GUEST_IMPORT(XamUserGetSigninState) { ctx.r3.u64 = ctx.r3.u32 == 0 ? 1 : 0; /* signed in locally */ }

// XamUserGetXUID(user, type, xuid*)
GUEST_IMPORT(XamUserGetXUID)
{
    if (ctx.r3.u32 != 0) { ctx.r3.u64 = ERROR_NO_SUCH_USER; return; }
    w64(ctx.r5.u32, kLocalXuid);
    ctx.r3.u64 = ERROR_SUCCESS;
}

// XamUserGetName(user, buffer, size)
GUEST_IMPORT(XamUserGetName)
{
    if (ctx.r3.u32 != 0) { ctx.r3.u64 = ERROR_NO_SUCH_USER; return; }
    const char name[] = "Player";
    uint32_t n = std::min<uint32_t>(ctx.r5.u32, sizeof(name));
    memcpy(g2h<char>(ctx.r4.u32), name, n);
    if (n) w8(ctx.r4.u32 + n - 1, 0);
    ctx.r3.u64 = ERROR_SUCCESS;
}

// XamUserGetSigninInfo(user, flags, X_USER_SIGNIN_INFO*)
// X_USER_SIGNIN_INFO (40 bytes): 0x0 xuid, 0x8 flags, 0xC signin_state, 0x10 guest_num,
//                                0x14 sponsor_user_index, 0x18 name[16]
GUEST_IMPORT(XamUserGetSigninInfo)
{
    uint32_t info = ctx.r5.u32;
    if (!info) { ctx.r3.u64 = 0x80070057; /* E_INVALIDARG */ return; }
    memset(g2h<void>(info), 0, 40);
    if (ctx.r3.u32 != 0) { ctx.r3.u64 = 0x80070525; /* HRESULT_FROM_WIN32(ERROR_NO_SUCH_USER) */ return; }
    w64(info + 0x0, kLocalXuid);
    w32(info + 0xC, 1); // signed in locally
    strcpy(g2h<char>(info + 0x18), "Player");
    ctx.r3.u64 = 0;
}

// ---- profile settings ----
// Setting id: type:4 (bits 28..31) | size:12 (bits 16..27) | id:16.
// X_USER_PROFILE_SETTING (40 bytes): 0x0 source, 0x8 xuid / user_index, 0x10 setting_id,
//   0x18 data.type (u8), 0x20 data value (int32/float/int64/double) or {size, ptr} for
//   WSTRING (4) / BINARY (6).
// Title-specific settings written by the title (its option/save blocks) are kept in
// userdata/profile_settings.bin and returned with source TITLE (2); others are NOT_SET (0).
namespace rt
{
    static std::mutex s_settingsMutex;
    static std::map<uint32_t, std::vector<uint8_t>> s_settings; // id -> raw value (BE scalar or bytes)
    static bool s_settingsLoaded = false;

    static fs::path SettingsPath() { return g_userRoot / "profile_settings.bin"; }

    static void LoadSettings()
    {
        if (s_settingsLoaded)
            return;
        s_settingsLoaded = true;
        FILE* f = _wfopen(SettingsPath().c_str(), L"rb");
        if (!f)
            return;
        uint32_t id, size;
        while (fread(&id, 4, 1, f) == 1 && fread(&size, 4, 1, f) == 1 && size <= 0x10000)
        {
            std::vector<uint8_t> v(size);
            if (size && fread(v.data(), 1, size, f) != size)
                break;
            s_settings[id] = std::move(v);
        }
        fclose(f);
    }

    static void SaveSettings()
    {
        FILE* f = _wfopen(SettingsPath().c_str(), L"wb");
        if (!f)
            return;
        for (auto& [id, v] : s_settings)
        {
            uint32_t size = uint32_t(v.size());
            fwrite(&id, 4, 1, f);
            fwrite(&size, 4, 1, f);
            fwrite(v.data(), 1, size, f);
        }
        fclose(f);
    }

    static bool SettingIsBuffer(uint32_t id) { uint32_t t = id >> 28; return t == 4 || t == 6; }
}

// XamUserReadProfileSettings(title_id, user, xuid_count, xuids*, setting_count, setting_ids*,
//                            buffer_size*, buffer, overlapped)
GUEST_IMPORT(XamUserReadProfileSettings)
{
    uint32_t user = ctx.r4.u32, xuidCount = ctx.r5.u32, xuids = ctx.r6.u32;
    uint32_t count = ctx.r7.u32, ids = ctx.r8.u32, sizePtr = ctx.r9.u32, buffer = ctx.r10.u32;
    uint32_t overlapped = r32(ctx.r1.u32 + 0x54);
    if (count < 1 || count > 32 || !sizePtr) { ctx.r3.u64 = ERROR_INVALID_PARAMETER; return; }

    uint32_t entries = xuids ? std::max<uint32_t>(xuidCount, 1) : 1;
    uint32_t dataSize = 0;
    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t id = r32(ids + i * 4);
        if (SettingIsBuffer(id))
            dataSize += (id >> 16) & 0xFFF;
    }
    uint32_t needed = 8 + entries * (count * 40 + dataSize);
    if (!buffer || r32(sizePtr) < needed)
    {
        w32(sizePtr, needed);
        ctx.r3.u64 = ERROR_INSUFFICIENT_BUFFER;
        return;
    }
    if (user != 0 && !xuids) { ctx.r3.u64 = CompleteOverlapped(overlapped, ERROR_FUNCTION_FAILED); return; }

    std::lock_guard lock(s_settingsMutex);
    LoadSettings();
    memset(g2h<void>(buffer), 0, needed);
    uint32_t settings = buffer + 8;
    uint32_t extra = settings + count * 40;
    w32(buffer + 0, count);
    w32(buffer + 4, settings);
    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t id = r32(ids + i * 4), s = settings + i * 40;
        auto it = s_settings.find(id);
        w32(s + 0x0, it != s_settings.end() ? 2 : 0); // source: TITLE / NOT_SET
        if (xuids) w64(s + 0x8, kLocalXuid); else w32(s + 0x8, user);
        w32(s + 0x10, id);
        w8(s + 0x18, uint8_t(id >> 28));
        if (SettingIsBuffer(id))
        {
            uint32_t cap = (id >> 16) & 0xFFF;
            uint32_t n = it != s_settings.end() ? std::min<uint32_t>(cap, uint32_t(it->second.size())) : 0;
            if (n) memcpy(g2h<void>(extra), it->second.data(), n);
            w32(s + 0x20, n);
            w32(s + 0x24, extra);
            extra += cap;
        }
        else if (it != s_settings.end())
        {
            memcpy(g2h<void>(s + 0x20), it->second.data(), std::min<size_t>(8, it->second.size()));
        }
    }
    LOGI("XamUserReadProfileSettings: %u settings (first %08X)", count, r32(ids));
    ctx.r3.u64 = CompleteOverlapped(overlapped, ERROR_SUCCESS);
}

// XamUserWriteProfileSettings(title_id, user, setting_count, settings*, overlapped)
GUEST_IMPORT(XamUserWriteProfileSettings)
{
    uint32_t count = ctx.r5.u32, settings = ctx.r6.u32, overlapped = ctx.r7.u32;
    if (!count || !settings) { ctx.r3.u64 = ERROR_INVALID_PARAMETER; return; }
    std::lock_guard lock(s_settingsMutex);
    LoadSettings();
    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t s = settings + i * 40, id = r32(s + 0x10);
        std::vector<uint8_t> v;
        if (SettingIsBuffer(id))
        {
            uint32_t size = std::min<uint32_t>(r32(s + 0x20), 0x10000), ptr = r32(s + 0x24);
            if (ptr && size)
                v.assign(g2h<uint8_t>(ptr), g2h<uint8_t>(ptr) + size);
        }
        else
        {
            v.assign(g2h<uint8_t>(s + 0x20), g2h<uint8_t>(s + 0x20) + 8);
        }
        s_settings[id] = std::move(v);
    }
    SaveSettings();
    LOGI("XamUserWriteProfileSettings: %u settings (first %08X)", count, r32(settings + 0x10));
    ctx.r3.u64 = CompleteOverlapped(overlapped, ERROR_SUCCESS);
}

GUEST_IMPORT(XamUserCheckPrivilege) { if (ctx.r5.u32) w32(ctx.r5.u32, 1); ctx.r3.u64 = ERROR_SUCCESS; }
GUEST_IMPORT(XamUserAreUsersFriends) { if (ctx.r6.u32) w32(ctx.r6.u32, 0); ctx.r3.u64 = CompleteOverlapped(ctx.r7.u32, ERROR_SUCCESS); }
GUEST_IMPORT(XamUserCreateStatsEnumerator) { ctx.r3.u64 = ERROR_NOT_LOGGED_ON; }
GUEST_IMPORT(XamUserCreateAchievementEnumerator) { ctx.r3.u64 = ERROR_NOT_LOGGED_ON; }

GUEST_IMPORT(XamGetSystemVersion) { ctx.r3.u64 = 0x20096B00; }
GUEST_IMPORT(XamGetCurrentTitleId) { ctx.r3.u64 = TitleId(); }

GUEST_IMPORT(XamGetExecutionId)
{
    static uint32_t info = 0;
    if (!info)
    {
        info = AllocSystem(0x20);
        uint32_t exec = FindXexHeaderField(g_module.xexHeader, 0x00018002);
        if (exec) memcpy(g2h<void>(info), g2h<void>(exec), 0x18);
    }
    w32(ctx.r3.u32, info);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------
// Input (host pads through SDL3 - Xbox, DualShock 4, DualSense...; user 0..3 = player slots)
// ---------------------------------------------------------------------------

namespace rt
{
    // Test aid: BAKUGAN_INPUT_SCRIPT="<seconds>:<hex buttons>,..." drives a virtual pad on user 0
    // (overriding any real pad) (e.g. "120:0010,120.3:0" taps START at 120 s; A = 1000).
    // Optional analog fields: "<t>:<buttons>/<LT>/<RT>/<LX>/<LY>/<RX>/<RY>" (e.g. "90:0/0/255" holds RT).
    static const auto g_processStart = std::chrono::steady_clock::now(); // static init = launch

    struct ScriptStep
    {
        double when;
        uint16_t buttons = 0;
        uint8_t lt = 0, rt = 0;
        int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    };

    // Test aid: BAKUGAN_INPUT_LIVE=<file> drives the virtual pad live from a file (re-read every
    // 30 ms): one line "<hex buttons>[/<LT>/<RT>/<LX>/<LY>/<RX>/<RY>]", e.g. "1000" holds A, "0"
    // releases everything; "off" hands the pad back to the real controller. Lets a tool walk
    // through menus step by step.
    static bool LivePad(XINPUT_STATE& st)
    {
        static const char* path = getenv("BAKUGAN_INPUT_LIVE");
        if (!path)
            return false;
        static std::string last;
        static ScriptStep cur{0.0};
        static DWORD packet = 1;
        static auto lastRead = std::chrono::steady_clock::time_point{};
        auto now = std::chrono::steady_clock::now();
        if (now - lastRead > std::chrono::milliseconds(30))
        {
            lastRead = now;
            std::string text;
            if (FILE* f = fopen(path, "rb"))
            {
                char buf[128] = {};
                size_t n = fread(buf, 1, sizeof(buf) - 1, f);
                fclose(f);
                text.assign(buf, n);
                text = text.substr(0, text.find_first_of("\r\n"));
            }
            if (text != last)
            {
                last = text;
                ScriptStep step{0.0};
                step.buttons = uint16_t(strtoul(text.c_str(), nullptr, 16));
                int16_t* axes[] = {&step.lx, &step.ly, &step.rx, &step.ry};
                size_t slash = text.find('/');
                for (int field = 0; slash != std::string::npos && field < 6; field++)
                {
                    long v = strtol(text.c_str() + slash + 1, nullptr, 10);
                    if (field == 0) step.lt = uint8_t(v);
                    else if (field == 1) step.rt = uint8_t(v);
                    else *axes[field - 2] = int16_t(v);
                    slash = text.find('/', slash + 1);
                }
                cur = step;
                packet++;
                if (text == "off")
                    LOGI("Live pad: off (real pad)");
                LOGI("Live pad: buttons %04X LT %u RT %u L(%d,%d) R(%d,%d)", cur.buttons, cur.lt, cur.rt, cur.lx, cur.ly, cur.rx, cur.ry);
            }
        }
        if (last == "off")
            return false;
        memset(&st, 0, sizeof(st));
        st.dwPacketNumber = packet;
        st.Gamepad.wButtons = cur.buttons;
        st.Gamepad.bLeftTrigger = cur.lt;
        st.Gamepad.bRightTrigger = cur.rt;
        st.Gamepad.sThumbLX = cur.lx;
        st.Gamepad.sThumbLY = cur.ly;
        st.Gamepad.sThumbRX = cur.rx;
        st.Gamepad.sThumbRY = cur.ry;
        return true;
    }

    static bool ScriptedPad(XINPUT_STATE& st)
    {
        if (LivePad(st))
            return true;
        // Measured from process start (not from the first input poll, ~20 s later).
        static const auto start = g_processStart;
        static const std::vector<ScriptStep> script = [] {
            std::vector<ScriptStep> s;
            if (const char* env = getenv("BAKUGAN_INPUT_SCRIPT"))
            {
                std::string str = env;
                size_t pos = 0;
                while (pos < str.size())
                {
                    size_t end = str.find(',', pos);
                    std::string item = str.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                    size_t colon = item.find(':');
                    if (colon != std::string::npos)
                    {
                        // "<t>:<buttons>[/<LT>/<RT>/<LX>/<LY>/<RX>/<RY>]" (decimal triggers 0..255, sticks -32768..32767)
                        ScriptStep step{atof(item.substr(0, colon).c_str())};
                        std::string rest = item.substr(colon + 1);
                        step.buttons = uint16_t(strtoul(rest.c_str(), nullptr, 16));
                        int16_t* axes[] = {&step.lx, &step.ly, &step.rx, &step.ry};
                        size_t slash = rest.find('/');
                        for (int field = 0; slash != std::string::npos && field < 6; field++)
                        {
                            long v = strtol(rest.c_str() + slash + 1, nullptr, 10);
                            if (field == 0) step.lt = uint8_t(v);
                            else if (field == 1) step.rt = uint8_t(v);
                            else *axes[field - 2] = int16_t(v);
                            slash = rest.find('/', slash + 1);
                        }
                        s.push_back(step);
                    }
                    if (end == std::string::npos)
                        break;
                    pos = end + 1;
                }
            }
            return s;
        }();
        if (script.empty())
            return false;
        double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        // BAKUGAN_INPUT_SCRIPT_RELEASE: 0.5 s after the last step the real pad (and the name window) take over.
        static const bool release = getenv("BAKUGAN_INPUT_SCRIPT_RELEASE") != nullptr;
        if (release && t > script.back().when + 0.5)
            return false;
        static const ScriptStep idle{0.0};
        const ScriptStep* cur = &idle;
        for (auto& step : script)
            if (t >= step.when)
                cur = &step;
        static const ScriptStep* last = &idle;
        static DWORD packet = 1;
        if (cur != last)
        {
            last = cur;
            packet++;
            LOGI("Scripted pad: buttons %04X LT %u RT %u L(%d,%d) R(%d,%d) at %.1f s", cur->buttons, cur->lt, cur->rt,
                 cur->lx, cur->ly, cur->rx, cur->ry, t);
        }
        memset(&st, 0, sizeof(st));
        st.dwPacketNumber = packet;
        st.Gamepad.wButtons = cur->buttons;
        st.Gamepad.bLeftTrigger = cur->lt;
        st.Gamepad.bRightTrigger = cur->rt;
        st.Gamepad.sThumbLX = cur->lx;
        st.Gamepad.sThumbLY = cur->ly;
        st.Gamepad.sThumbRX = cur->rx;
        st.Gamepad.sThumbRY = cur->ry;
        return true;
    }
}

// Call counters (traced with the imports).
static std::atomic<uint32_t> s_inputCalls[3];
static void CountInput(int which)
{
    static std::atomic<uint64_t> last{ 0 };
    s_inputCalls[which]++;
    uint64_t now = GetTickCount64();
    uint64_t prev = last.load();
    if (now - prev > 5000 && last.compare_exchange_strong(prev, now) && g_traceImports)
        LOGI("input calls: state %u, keystrokeEx %u, caps %u", s_inputCalls[0].exchange(0), s_inputCalls[1].exchange(0), s_inputCalls[2].exchange(0));
}

// Host pads come from vestroia::pad (SDL3: Xbox, DualShock 4, DualSense, ...), already in the
// XInput layout. The input script (test aid) takes priority over a real pad on user 0.
// Player 1 is also the keyboard and the mouse (input/kbm.h), with or without a controller. `consume`: the
// game's own read of the state.
static bool HostPad(uint32_t user, XINPUT_STATE& st, bool consume = false)
{
    if (user >= 4)
        return false;
    vestroia::pad::State s;
    uint32_t packet = 0;
    const bool keyboard = user == 0 && rt::kbm::Enabled();
    if (!vestroia::pad::Get(int(user), s, &packet) && !keyboard)
        return false;
    if (keyboard)
    {
        vestroia::pad::State k;
        rt::kbm::Pad(k, consume);
        vestroia::pad::Merge(s, k);
        static std::mutex mutex;
        static vestroia::pad::State last;
        static uint32_t changes = 0;
        std::lock_guard lock(mutex);
        if (memcmp(&k, &last, sizeof(k)) != 0)
            last = k, changes++;
        packet += changes;
    }
    // The Project Vestroia menu is open (or its closing press is still held): neutral pad.
    if (rt::gpu::menu::InputBlocked())
        s = vestroia::pad::State{};
    s.buttons &= ~vestroia::pad::kGuide; // the PS / Xbox button opens our menu, not a game input
    memset(&st, 0, sizeof(st));
    st.dwPacketNumber = packet;
    st.Gamepad.wButtons = s.buttons;
    st.Gamepad.bLeftTrigger = s.lt;
    st.Gamepad.bRightTrigger = s.rt;
    st.Gamepad.sThumbLX = s.lx;
    st.Gamepad.sThumbLY = s.ly;
    st.Gamepad.sThumbRX = s.rx;
    st.Gamepad.sThumbRY = s.ry;
    return true;
}

static bool ReadPad(uint32_t user, XINPUT_STATE& st, bool* scripted, bool consume)
{
    if (user == 0 && ScriptedPad(st))
    {
        if (scripted)
            *scripted = true;
        return true;
    }
    if (scripted)
        *scripted = false;
    return HostPad(user, st, consume);
}

static bool PadState(uint32_t user, XINPUT_STATE& st, bool* scripted = nullptr, bool consume = false)
{
    if (!ReadPad(user, st, scripted, consume))
        return false;
    // Title screen: any button goes on, like A (the game itself only takes a few).
    if (rt::kbm::OnTitle() && (st.Gamepad.wButtons || st.Gamepad.bLeftTrigger > 128 || st.Gamepad.bRightTrigger > 128))
        st.Gamepad.wButtons = vestroia::pad::kA;
    return true;
}

// XamInputGetCapabilities(user, flags, caps*)
GUEST_IMPORT(XamInputGetCapabilities)
{
    CountInput(2);
    uint32_t user = ctx.r3.u32 & 0xFF;
    XINPUT_STATE st;
    if (!PadState(user, st))
    {
        ctx.r3.u64 = ERROR_DEVICE_NOT_CONNECTED;
        return;
    }
    // A standard Xbox 360 gamepad, whatever the real controller is.
    uint32_t c = ctx.r5.u32;
    memset(g2h<void>(c), 0, 0x14);
    w8(c + 0, XINPUT_DEVTYPE_GAMEPAD);
    w8(c + 1, XINPUT_DEVSUBTYPE_GAMEPAD);
    w16(c + 2, 0);
    w16(c + 4, 0xF3FF);
    w8(c + 6, 0xFF);
    w8(c + 7, 0xFF);
    w16(c + 8, 0xFFC0);
    w16(c + 10, 0xFFC0);
    w16(c + 12, 0xFFC0);
    w16(c + 14, 0xFFC0);
    w16(c + 16, 0xFFFF);
    w16(c + 18, 0xFFFF);
    ctx.r3.u64 = ERROR_SUCCESS;
}

GUEST_IMPORT(XamInputGetState)
{
    CountInput(0);
    uint32_t user = ctx.r3.u32 & 0xFF;
    XINPUT_STATE st;
    if (!PadState(user, st, nullptr, true))
    {
        ctx.r3.u64 = ERROR_DEVICE_NOT_CONNECTED;
        return;
    }
    uint32_t s = ctx.r5.u32;
    w32(s + 0, st.dwPacketNumber);
    w16(s + 4, st.Gamepad.wButtons);
    w8(s + 6, st.Gamepad.bLeftTrigger);
    w8(s + 7, st.Gamepad.bRightTrigger);
    w16(s + 8, uint16_t(st.Gamepad.sThumbLX));
    w16(s + 10, uint16_t(st.Gamepad.sThumbLY));
    w16(s + 12, uint16_t(st.Gamepad.sThumbRX));
    w16(s + 14, uint16_t(st.Gamepad.sThumbRY));
    ctx.r3.u64 = ERROR_SUCCESS;
}

// XamInputSetState(user, flags, vibration*)
GUEST_IMPORT(XamInputSetState)
{
    uint32_t user = ctx.r3.u32 & 0xFF;
    XINPUT_STATE st;
    if (user >= 4 || !HostPad(user, st))
    {
        ctx.r3.u64 = ERROR_DEVICE_NOT_CONNECTED;
        return;
    }
    vestroia::pad::SetRumble(int(user), r16(ctx.r5.u32), r16(ctx.r5.u32 + 2));
    ctx.r3.u64 = ERROR_SUCCESS;
}

// Keystroke events (menus with key repeat use these instead of the raw state), synthesized from
// the pad state like XInputGetKeystroke does: down / up / repeat (after 400 ms, every 100 ms), and
// each thumbstick reported as one of 8 directions.
namespace
{
    struct KeyEvent { uint16_t vk, flags; };
    struct PadKeys
    {
        uint64_t held = 0; // bit per synthesized key
        uint64_t downAt[64] = {};
        uint64_t lastRepeat[64] = {};
        std::deque<KeyEvent> queue;
    };
    PadKeys s_padKeys[4];
    std::mutex s_padKeysMutex;

    // Bit index -> VK_PAD code. 0..15 buttons (XINPUT bit order), 16/17 triggers, 18..25 left stick
    // U D R L UL UR DR DL, 26..33 right stick (same order).
    constexpr uint16_t kPadVk[34] = {
        0x5810, 0x5811, 0x5812, 0x5813, 0x5814, 0x5815, 0x5816, 0x5817, // dpad U D L R, start, back, LS, RS
        0x5805, 0x5804, 0, 0, 0x5800, 0x5801, 0x5802, 0x5803,             // LB RB - - A B X Y
        0x5806, 0x5807,                                                   // LT RT
        0x5820, 0x5821, 0x5822, 0x5823, 0x5824, 0x5825, 0x5826, 0x5827,   // left stick
        0x5830, 0x5831, 0x5832, 0x5833, 0x5834, 0x5835, 0x5836, 0x5837,   // right stick
    };

    // 8-way direction of a stick (bit offset 0..7 as in kPadVk), -1 inside the dead zone.
    int StickDirection(int x, int y)
    {
        if (x * x + y * y < 16000 * 16000)
            return -1;
        // Sector of 45 degrees, centered on each direction.
        double angle = atan2(double(y), double(x)) * 180.0 / 3.14159265358979; // 0 = right, 90 = up
        if (angle < 0)
            angle += 360.0;
        int sector = int((angle + 22.5) / 45.0) % 8; // 0 R, 1 UR, 2 U, 3 UL, 4 L, 5 DL, 6 D, 7 DR
        static constexpr int kOffset[8] = { 2, 5, 0, 4, 3, 7, 1, 6 };
        return kOffset[sector];
    }

    uint64_t KeyBits(const XINPUT_STATE& st)
    {
        uint64_t bits = st.Gamepad.wButtons & 0xF3FF; // XINPUT button bits map 1:1 to indices 0..15
        if (st.Gamepad.bLeftTrigger > 30) bits |= 1ull << 16;
        if (st.Gamepad.bRightTrigger > 30) bits |= 1ull << 17;
        int l = StickDirection(st.Gamepad.sThumbLX, st.Gamepad.sThumbLY);
        int r = StickDirection(st.Gamepad.sThumbRX, st.Gamepad.sThumbRY);
        if (l >= 0) bits |= 1ull << (18 + l);
        if (r >= 0) bits |= 1ull << (26 + r);
        return bits;
    }

    // Updates the key events of `user` from its current state; returns the next event, if any.
    bool NextKey(uint32_t user, const XINPUT_STATE& st, KeyEvent& out)
    {
        std::lock_guard lock(s_padKeysMutex);
        PadKeys& k = s_padKeys[user];
        uint64_t now = GetTickCount64();
        uint64_t bits = KeyBits(st);
        for (uint32_t i = 0; i < 34; i++)
        {
            if (!kPadVk[i])
                continue;
            uint64_t m = 1ull << i;
            if ((bits & m) && !(k.held & m))
            {
                k.queue.push_back({ kPadVk[i], 1 }); // KEYDOWN
                k.downAt[i] = k.lastRepeat[i] = now;
            }
            else if (!(bits & m) && (k.held & m))
                k.queue.push_back({ kPadVk[i], 2 }); // KEYUP
            else if ((bits & m) && now - k.downAt[i] > 400 && now - k.lastRepeat[i] > 100)
            {
                k.queue.push_back({ kPadVk[i], 5 }); // KEYDOWN | REPEAT
                k.lastRepeat[i] = now;
            }
        }
        k.held = bits;
        if (k.queue.empty())
            return false;
        out = k.queue.front();
        k.queue.pop_front();
        return true;
    }

    // Returns ERROR_SUCCESS / ERROR_EMPTY / ERROR_DEVICE_NOT_CONNECTED and fills the keystroke.
    uint32_t GetKeystroke(uint32_t user, uint32_t keystroke, uint32_t& outUser)
    {
        constexpr uint32_t ERROR_EMPTY_ = 0x10D2;
        bool any = false;
        for (uint32_t u = 0; u < 4; u++)
        {
            if (user != 0xFF && u != user)
                continue;
            XINPUT_STATE st;
            if (!PadState(u, st))
                continue;
            any = true;
            KeyEvent e{};
            if (!NextKey(u, st, e))
                continue;
            w16(keystroke + 0, e.vk);
            w16(keystroke + 2, 0);
            w16(keystroke + 4, e.flags);
            w8(keystroke + 6, uint8_t(u));
            w8(keystroke + 7, 0);
            outUser = u;
            return ERROR_SUCCESS;
        }
        return any ? ERROR_EMPTY_ : ERROR_DEVICE_NOT_CONNECTED;
    }
}

// XamInputGetKeystrokeEx(user_index*, flags, keystroke*)
GUEST_IMPORT(XamInputGetKeystrokeEx)
{
    CountInput(1);
    if (g_traceImports)
        LOGT("XamInputGetKeystrokeEx(user=%08X, flags=%08X)", ctx.r3.u32 ? r32(ctx.r3.u32) : 0xFFFFFFFF, ctx.r4.u32);
    uint32_t userPtr = ctx.r3.u32;
    uint32_t user = userPtr ? (r32(userPtr) & 0xFF) : 0;
    uint32_t outUser = 0;
    uint32_t r = GetKeystroke(user, ctx.r5.u32, outUser);
    if (r == ERROR_SUCCESS && userPtr)
        w32(userPtr, outUser);
    ctx.r3.u64 = r;
}

// ---------------------------------------------------------------------------
// Content (saves). XamContentCreateEx mounts a content package as a device ("save:" etc.)
// backed by userdata/content/<file name>.
// XCONTENT_DATA: 0x0 device_id, 0x4 content_type, 0x8 display_name[128] (wchar BE), 0x108 file_name[42]
// ---------------------------------------------------------------------------

// XamContentCreateEx(user, root_name, content_data*, flags, disposition*, license_mask*, cache_size, content_size, overlapped*)
GUEST_IMPORT(XamContentCreateEx)
{
    std::string root = g2h<const char>(ctx.r4.u32);
    uint32_t data = ctx.r5.u32, flags = ctx.r6.u32, dispPtr = ctx.r7.u32, licPtr = ctx.r8.u32;
    uint32_t overlapped = r32(ctx.r1.u32 + 0x54); // 9th argument (content_size is one 64-bit register)
    std::string fileName(g2h<const char>(data + 0x108), strnlen(g2h<const char>(data + 0x108), 42));
    uint32_t contentType = r32(data + 4);

    char typeDir[16];
    snprintf(typeDir, sizeof(typeDir), "%08X", contentType);
    fs::path dir = g_userRoot / "content" / typeDir / fileName;
    bool exists = fs::exists(dir);

    // flags: 1 CREATE_NEW, 2 CREATE_ALWAYS, 3 OPEN_EXISTING, 4 OPEN_ALWAYS, 5 TRUNCATE_EXISTING
    uint32_t mode = flags & 0xF;
    uint32_t result = ERROR_SUCCESS;
    uint32_t disposition = exists ? 2 : 1; // 1 = created, 2 = opened
    if ((mode == 3 || mode == 5) && !exists)
        result = ERROR_FILE_NOT_FOUND;
    else if (mode == 1 && exists)
        result = ERROR_ALREADY_EXISTS;
    else
    {
        std::error_code ec;
        if (mode == 2 && exists) fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        MountDevice(root, dir);
    }
    if (dispPtr) w32(dispPtr, disposition);
    if (licPtr) w32(licPtr, 0xFFFFFFFF);
    LOGI("XamContentCreateEx(%s:, '%s', type %08X, flags %X) -> %u", root.c_str(), fileName.c_str(), contentType, flags, result);
    ctx.r3.u64 = CompleteOverlapped(overlapped, result);
}

// XamContentClose(root_name, overlapped*)
GUEST_IMPORT(XamContentClose) { ctx.r3.u64 = CompleteOverlapped(ctx.r4.u32, ERROR_SUCCESS); }
GUEST_IMPORT(XamContentFlush) { ctx.r3.u64 = CompleteOverlapped(ctx.r4.u32, ERROR_SUCCESS); }

// XamContentDelete(user, content_data*, overlapped*)
GUEST_IMPORT(XamContentDelete)
{
    uint32_t data = ctx.r4.u32;
    std::string fileName(g2h<const char>(data + 0x108), strnlen(g2h<const char>(data + 0x108), 42));
    char typeDir[16];
    snprintf(typeDir, sizeof(typeDir), "%08X", r32(data + 4));
    std::error_code ec;
    fs::remove_all(g_userRoot / "content" / typeDir / fileName, ec);
    ctx.r3.u64 = CompleteOverlapped(ctx.r5.u32, ERROR_SUCCESS);
}

GUEST_IMPORT(XamContentGetCreator)
{
    if (ctx.r5.u32) w32(ctx.r5.u32, 1);
    if (ctx.r6.u32) w64(ctx.r6.u32, kLocalXuid);
    ctx.r3.u64 = CompleteOverlapped(ctx.r7.u32, ERROR_SUCCESS);
}

GUEST_IMPORT(XamContentGetLicenseMask) { if (ctx.r3.u32) w32(ctx.r3.u32, 0xFFFFFFFF); ctx.r3.u64 = CompleteOverlapped(ctx.r4.u32, ERROR_SUCCESS); }
// XamContentSetThumbnail(user, content_data*, buffer, buffer_size, overlapped*): the thumbnail is
// accepted and dropped (saves are plain folders here).
GUEST_IMPORT(XamContentSetThumbnail)
{
    LOGI("XamContentSetThumbnail(%u bytes)", ctx.r6.u32);
    ctx.r3.u64 = CompleteOverlapped(ctx.r7.u32, ERROR_SUCCESS);
}
GUEST_IMPORT(XamContentGetThumbnail) { ctx.r3.u64 = ERROR_FILE_NOT_FOUND; }

// Device: a single hard drive, id 1.
GUEST_IMPORT(XamContentGetDeviceState) { ctx.r3.u64 = CompleteOverlapped(ctx.r4.u32, ctx.r3.u32 == 1 ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED); }

// XamContentGetDeviceData(device_id, XDEVICE_DATA*)
GUEST_IMPORT(XamContentGetDeviceData)
{
    if (ctx.r3.u32 != 1) { ctx.r3.u64 = ERROR_DEVICE_NOT_CONNECTED; return; }
    uint32_t d = ctx.r4.u32;
    memset(g2h<void>(d), 0, 0x50);
    w32(d + 0x0, 1);                      // device id
    w32(d + 0x4, 1);                      // device type: HDD
    w64(d + 0x8, 20ull << 30);            // total bytes
    w64(d + 0x10, 10ull << 30);           // free bytes
    const char* name = "Hard Drive";
    for (int i = 0; name[i]; i++) w16(d + 0x18 + i * 2, uint16_t(name[i]));
    ctx.r3.u64 = ERROR_SUCCESS;
}

GUEST_IMPORT(XamContentGetDeviceName)
{
    const char* name = "Hard Drive";
    uint32_t n = std::min<uint32_t>(ctx.r5.u32, uint32_t(strlen(name) + 1));
    for (uint32_t i = 0; i < n; i++) w16(ctx.r4.u32 + i * 2, i + 1 < n ? uint16_t(name[i]) : 0);
    ctx.r3.u64 = ERROR_SUCCESS;
}

// Enumerators: return a handle that yields nothing.
struct EmptyEnumerator : KernelObject { const char* TypeName() const override { return "enum"; } };

GUEST_IMPORT(XamContentCreateEnumerator)
{
    // (user, device_id, content_type, flags, items, buffer_size*, handle*)
    if (ctx.r8.u32) w32(ctx.r8.u32, 0x200);
    w32(ctx.r9.u32, CreateHandle(std::make_shared<EmptyEnumerator>()));
    ctx.r3.u64 = ERROR_SUCCESS;
}

GUEST_IMPORT(XamContentCreateDeviceEnumerator)
{
    if (ctx.r6.u32) w32(ctx.r6.u32, 0x50);
    w32(ctx.r7.u32, CreateHandle(std::make_shared<EmptyEnumerator>()));
    ctx.r3.u64 = ERROR_SUCCESS;
}

GUEST_IMPORT(XamCreateEnumeratorHandle)
{
    LOGW("XamCreateEnumeratorHandle stubbed");
    ctx.r3.u64 = ERROR_FUNCTION_FAILED;
}

GUEST_IMPORT(XamGetPrivateEnumStructureFromHandle) { ctx.r3.u64 = ERROR_INVALID_PARAMETER; }
GUEST_IMPORT(XamContentInstall) { ctx.r3.u64 = ERROR_FUNCTION_FAILED; }
GUEST_IMPORT(XamContentLaunchImage) { ctx.r3.u64 = ERROR_FUNCTION_FAILED; }
GUEST_IMPORT(XamContentResolve) { ctx.r3.u64 = ERROR_FUNCTION_FAILED; }

// ---------------------------------------------------------------------------
// System UI: no UI is shown; calls complete immediately.
// ---------------------------------------------------------------------------
#define UI_STUB(name, overlappedExpr)                                            \
    GUEST_IMPORT(name)                                                           \
    {                                                                            \
        LOGI(#name " (no UI)");                                                  \
        ctx.r3.u64 = CompleteOverlapped(overlappedExpr, ERROR_SUCCESS);          \
    }

UI_STUB(XamShowSigninUI, 0)
UI_STUB(XamShowSigninUIp, 0)
UI_STUB(XamShowFriendsUI, 0)
UI_STUB(XamShowPlayersUI, 0)
UI_STUB(XamShowMessagesUI, 0)
UI_STUB(XamShowWordRegisterUI, 0)
UI_STUB(XamShowQuickChatUI, 0)
UI_STUB(XamShowGameVoiceChannelUI, 0)
UI_STUB(XamShowVoiceMailUI, 0)
UI_STUB(XamShowGamerCardUIForXUID, 0)
UI_STUB(XamShowAchievementsUI, 0)
UI_STUB(XamShowPlayerReviewUI, 0)
UI_STUB(XamShowMarketplaceUI, 0)
UI_STUB(XamShowMessageComposeUI, 0)
UI_STUB(XamShowGameInviteUI, 0)
UI_STUB(XamShowFriendRequestUI, 0)
UI_STUB(XamShowGoldUpgradeUI, 0)

// XamShowDeviceSelectorUI(user, content_type, content_flags, total_requested, device_id*, overlapped*)
GUEST_IMPORT(XamShowDeviceSelectorUI)
{
    w32(ctx.r7.u32, 1);
    LOGI("XamShowDeviceSelectorUI -> device 1");
    SystemUiShown();
    ctx.r3.u64 = CompleteOverlapped(ctx.r8.u32, ERROR_SUCCESS);
}

// XamShowMessageBoxUI(user, title, text, button_count, buttons, focus, flags, result*, overlapped*)
GUEST_IMPORT(XamShowMessageBoxUI)
{
    std::string text;
    for (uint32_t a = ctx.r5.u32; a && r16(a); a += 2) { uint16_t c = r16(a); text += c < 0x80 ? char(c) : '?'; }
    LOGW("XamShowMessageBoxUI: %s", text.c_str());
    SystemUiShown();
    uint32_t resultPtr = ctx.r10.u32;               // 8th argument
    uint32_t overlapped = r32(ctx.r1.u32 + 0x54);   // 9th argument (first stack slot)
    if (resultPtr) w32(resultPtr, ctx.r8.u32); // focused button
    ctx.r3.u64 = CompleteOverlapped(overlapped, ERROR_SUCCESS);
}

// XamShowKeyboardUI(user, flags, default, title, description, buffer, length, overlapped*)
GUEST_IMPORT(XamShowKeyboardUI)
{
    // The on-screen keyboard becomes a small host text box (story mode asks for the player's
    // name; an empty answer is rejected and asked again). Automated runs (input script) and
    // BAKUGAN_PLAYER_NAME answer at once.
    uint32_t flags = ctx.r4.u32, def = ctx.r5.u32, title = ctx.r6.u32, desc = ctx.r7.u32;
    uint32_t buf = ctx.r8.u32, len = ctx.r9.u32, overlapped = ctx.r10.u32;
    auto readWide = [](uint32_t a) {
        std::wstring w;
        for (; a && r16(a); a += 2)
            w += wchar_t(r16(a));
        return w;
    };
    std::wstring initial = readWide(def);
    std::wstring titleText = readWide(title), descText = readWide(desc);
    auto finish = [buf, len, overlapped, flags](std::wstring answer, bool ok, bool async = false) {
        uint32_t i = 0;
        if (ok)
            for (; i < answer.size() && i + 1 < len; i++)
                w16(buf + i * 2, uint16_t(answer[i]));
        if (len)
            w16(buf + i * 2, 0);
        std::string ascii;
        for (wchar_t c : answer)
            ascii += c < 0x80 ? char(c) : '?';
        LOGI("XamShowKeyboardUI(flags=%08X, len=%u) -> %s '%s'", flags, len, ok ? "ok" : "cancelled", ascii.c_str());
        // Complete first: the game checks the overlapped result as soon as it sees the UI close.
        uint32_t r = CompleteOverlapped(overlapped, ok ? ERROR_SUCCESS : ERROR_CANCELLED);
        // The game reads the result in its per-frame poll only while its "keyboard pending" flag
        // is set, and XN_SYS_UI closed clears that flag: give it a few frames to see the result.
        if (async)
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        BroadcastNotification(0x00000009, 0); // XN_SYS_UI closed
        return r;
    };
    BroadcastNotification(0x00000009, 1); // XN_SYS_UI opened
    const char* fixed = getenv("BAKUGAN_PLAYER_NAME");
    XINPUT_STATE probe;
    // Input script still driving the pad (not released). The live pad is a person's helper:
    // the name box opens normally for them to type.
    bool scripted = ScriptedPad(probe) && !getenv("BAKUGAN_INPUT_LIVE");
    if (fixed || (scripted && !getenv("BAKUGAN_PROMPT_AUTO")) || !overlapped)
    {
        std::wstring answer = initial;
        if (fixed)
            answer = std::wstring(fixed, fixed + strlen(fixed));
        else if (answer.empty())
            answer = L"Player";
        if (!overlapped && !fixed && !scripted)
            PromptText(titleText, descText, answer, len ? len - 1 : 0);
        ctx.r3.u64 = finish(answer, true);
        return;
    }
    w32(overlapped + 0x0, ERROR_IO_PENDING); // XHasOverlappedIoCompleted polls this
    w32(overlapped + 0x18, ERROR_IO_PENDING);
    std::thread([=]() mutable {
        std::wstring answer = initial.empty() ? L"Player" : initial;
        if (const char* delay = getenv("BAKUGAN_PROMPT_AUTO")) // test: async answer without a window
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(atoi(delay)));
            finish(answer, true, true);
            return;
        }
        answer = initial; // the name screen starts with the game's default (usually empty)
        bool ok = PromptText(titleText, descText.empty() ? L"Enter a name:" : descText, answer, len ? len - 1 : 0);
        if (ok && answer.empty())
            answer = L"Player";
        finish(answer, ok, true);
    }).detach();
    ctx.r3.u64 = ERROR_IO_PENDING;
}

GUEST_IMPORT(XamShowDirtyDiscErrorUI)
{
    LOGE("XamShowDirtyDiscErrorUI - the title failed to read game data");
    ExitProcess(1);
}

// ---------------------------------------------------------------------------
// Notifications
// ---------------------------------------------------------------------------

// XamNotifyCreateListener(mask, unk) -> handle
GUEST_IMPORT(XamNotifyCreateListener)
{
    auto l = std::make_shared<NotifyListener>();
    l->mask = ctx.r3.u64;
    l->header = AllocSystem(0x20);
    InitDispatcherHeader(l->header, kNotificationEvent, 0);
    // Initial state: user 0 signed in, system UI closed.
    if (l->mask & 1)
    {
        l->queue.push_back({ 0x0000000A, 1 });  // XN_SYS_SIGNINCHANGED
        l->queue.push_back({ 0x00000009, 0 });  // XN_SYS_UI (closed)
        SetEvent(l->header);
    }
    {
        std::lock_guard lock(s_listenersMutex);
        s_listeners.push_back(l);
    }
    ctx.r3.u64 = CreateHandle(l);
}

// XNotifyGetNext(handle, match_id, id*, param*) -> bool
GUEST_IMPORT(XNotifyGetNext)
{
    auto l = LookupHandleAs<NotifyListener>(ctx.r3.u32);
    if (!l) { ctx.r3.u64 = 0; return; }
    std::lock_guard lock(l->mutex);
    uint32_t match = ctx.r4.u32;
    for (auto it = l->queue.begin(); it != l->queue.end(); ++it)
    {
        if (match == 0 || it->first == match)
        {
            if (ctx.r5.u32) w32(ctx.r5.u32, it->first);
            if (ctx.r6.u32) w32(ctx.r6.u32, it->second);
            LOGI("XNotifyGetNext -> %08X param %08X", it->first, it->second);
            l->queue.erase(it);
            if (l->queue.empty()) ResetEvent(l->header);
            ctx.r3.u64 = 1;
            return;
        }
    }
    ctx.r3.u64 = 0;
}

GUEST_IMPORT(XNotifyPositionUI) {}

// ---------------------------------------------------------------------------
// Misc
// ---------------------------------------------------------------------------
GUEST_IMPORT(XGetAVPack) { ctx.r3.u64 = 6; /* HDMI */ }
GUEST_IMPORT(XGetGameRegion) { ctx.r3.u64 = 0x00FF; /* NTSC-U */ }
GUEST_IMPORT(XGetLanguage) { ctx.r3.u64 = 1; /* English */ }

GUEST_IMPORT(XamLoaderTerminateTitle) { LOGI("XamLoaderTerminateTitle - exiting"); ExitProcess(0); }
GUEST_IMPORT(XamLoaderLaunchTitle) { LOGI("XamLoaderLaunchTitle - exiting"); ExitProcess(0); }

GUEST_IMPORT(XamReadTileToTexture) { ctx.r3.u64 = ERROR_FILE_NOT_FOUND; }
GUEST_IMPORT(XamParseGamerTileKey) { ctx.r3.u64 = ERROR_FILE_NOT_FOUND; }
GUEST_IMPORT(XamWriteGamerTile) { ctx.r3.u64 = ERROR_FUNCTION_FAILED; }
GUEST_IMPORT(XamReadString) { ctx.r3.u64 = ERROR_NOT_FOUND; }

// XMsgStartIORequest(app, message, overlapped, buffer, length)
static uint32_t StartIORequest(PPCContext& ctx)
{
    uint32_t app = ctx.r3.u32, message = ctx.r4.u32;
    if (app == 0xFB && message == 0x000B0008) // XUserWriteAchievements
    {
        achievements::OnWriteAchievements(ctx.r6.u32, ctx.r7.u32);
        return CompleteOverlapped(ctx.r5.u32, ERROR_SUCCESS);
    }
    LOGT("XMsgStartIORequest(%X, %08X): not supported", app, message);
    return CompleteOverlapped(ctx.r5.u32, ERROR_NOT_FOUND);
}
GUEST_IMPORT(XMsgStartIORequest) { ctx.r3.u64 = StartIORequest(ctx); }
GUEST_IMPORT(XMsgStartIORequestEx) { ctx.r3.u64 = StartIORequest(ctx); }
GUEST_IMPORT(XMsgInProcessCall) { ctx.r3.u64 = ERROR_NOT_FOUND; }
GUEST_IMPORT(XMsgSystemProcessCall) { ctx.r3.u64 = ERROR_NOT_FOUND; }
