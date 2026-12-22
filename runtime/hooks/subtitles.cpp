// Voices: which cutscene voice the game is playing, and how far it is.
//
// The sound thread updates every sound object in sub_8212C378: +8 is the file being streamed (0 = none), which keeps the
// beginning of the file: 32 bytes at +44 ("PASX", sizes) and the next ones, the format, at +124. +33 (not aligned) is the
// count of samples the voice has played. There is no name or number: those bytes are compared with the ones of the files
// the game has opened (the first 48 are different in every sound of the game).
//
// The opening has its voice inside the movie. Its time is the one of the pictures drawn since the movie was opened.
#include "subtitles.h"
#include "../common.h"

#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

using namespace rt;

extern "C" PPC_FUNC(__imp__sub_8212C378);

namespace
{
    constexpr int kCutscenes = 25;
    using Header = std::array<char, 48>;

    struct Known { int file = 0; uint32_t rate = 0; }; // file 0: not a cutscene voice
    struct Now { int file = 0; double seconds = 0; uint64_t at = 0; };
    std::mutex s_mutex;
    std::map<uint32_t, Now> s_now; // per sound object
    std::string s_movie;
    double s_movieSeconds = 0;
    uint64_t s_moviePicture = 0;
    std::map<Header, Known> s_opened;
}

PPC_FUNC(sub_8212C378)
{
    const uint32_t sound = ctx.r3.u32;
    __imp__sub_8212C378(ctx, base);
    const uint32_t stream = r32(sound + 8);
    std::lock_guard lock(s_mutex);
    Now now;
    if (stream && r32(stream + 44) == 0x50415358) // PASX
    {
        Header h;
        memcpy(h.data(), g2h<char>(stream + 44), 32);
        memcpy(h.data() + 32, g2h<char>(stream + 124), 16);
        if (const auto it = s_opened.find(h); it != s_opened.end() && it->second.file)
        {
            now.file = it->second.file;
            now.seconds = double(uint64_t(r32(sound + 33)) << 32 | r32(sound + 37)) / it->second.rate;
            now.at = GetTickCount64();
        }
    }
    Now& before = s_now[sound];
    if (now.file != before.file && now.file)
        LOGI("Cutscene voice vcm%04d", now.file);
    before = now;
}

namespace rt::voices
{
    Voice Playing()
    {
        const uint64_t tick = GetTickCount64();
        std::lock_guard lock(s_mutex);
        for (auto& [sound, now] : s_now)
            if (now.file && now.seconds > 0 && tick - now.at < 500)
            {
                char name[16];
                snprintf(name, sizeof(name), "vcm%04d", now.file);
                return { name, now.seconds };
            }
        if (!s_movie.empty() && s_moviePicture && tick - s_moviePicture < 500)
            return { s_movie, s_movieSeconds };
        return {};
    }

    std::string PlayerName()
    {
        // The save in memory: 4 profiles; the byte is the one being played (sub_821BBA90).
        constexpr uint32_t kSave = 0x829CA610, kProfile = 0x829CA40C, kProfileSize = 0x3660, kName = 0x120;
        const uint32_t owner = r32(kSave), save = owner ? r32(owner) : 0, profile = r8(kProfile);
        std::string name;
        if (save && profile < 4)
            for (uint32_t at = save + profile * kProfileSize + kName; name.size() < 12 && r16(at); at += 2)
                name += r16(at) < 256 ? char(r16(at)) : '?';
        return name;
    }

    void FileOpened(const std::filesystem::path& path)
    {
        if (path.extension() == ".pam")
        {
            std::lock_guard lock(s_mutex);
            s_movie = path.stem().string();
            s_movieSeconds = 0;
            s_moviePicture = 0;
            return;
        }
        if (path.extension() != ".past")
            return;
        std::ifstream in(path, std::ios::binary);
        Header h{};
        if (!in.read(h.data(), h.size()))
            return;
        Known k;
        const std::string name = path.stem().string();
        if (name.size() == 7 && name.starts_with("vcm"))
            k.file = atoi(name.c_str() + 3);
        for (int i = 36; i < 40; i++)
            k.rate = k.rate << 8 | uint8_t(h[size_t(i)]);
        if (k.file > kCutscenes || !k.rate)
            k.file = 0;
        std::lock_guard lock(s_mutex);
        s_opened[h] = k;
    }

    void MoviePicture()
    {
        const uint64_t tick = GetTickCount64();
        std::lock_guard lock(s_mutex);
        if (s_moviePicture)
            s_movieSeconds += double(std::min<uint64_t>(tick - s_moviePicture, 250)) / 1000; // stopped by the Esc menu: no jump
        s_moviePicture = tick;
    }
}

// The cutscenes advance 1/30 s per picture (sub_8235CD78: +1912 time in the shot, +1916 its length, +1924 the shot) and
// the voice goes on by itself: each picture that came late left the mouths a little more behind the voice, until the end
// of the scene. Now a scene that is behind takes one more step per picture until it is with the voice again: when the
// camera changes, where the jump is not seen, or at once if it is too late to wait for that.
extern "C" PPC_FUNC(__imp__sub_8235CD78);

PPC_FUNC(sub_8235CD78)
{
    constexpr float kStep = 1.f / 30;
    static uint32_t s_scene = 0, s_shot = 0;
    static float s_before = 0; // length of the shots already played
    static float s_length = 0;
    const uint32_t scene = ctx.r3.u32;
    auto number = [&](uint32_t at) { const uint32_t v = r32(scene + at); float f; memcpy(&f, &v, 4); return f; };
    auto position = [&] {
        const uint32_t shot = r32(scene + 1924);
        if (scene != s_scene || shot < s_shot || (!shot && number(1912) < s_before))
            s_before = 0;
        else if (shot != s_shot)
            s_before += s_length;
        s_scene = scene;
        s_shot = shot;
        s_length = number(1916);
        return s_before + number(1912);
    };
    position();
    __imp__sub_8235CD78(ctx, base);
    voices::Voice voice = voices::Playing();
    if (!voice.file.starts_with("vcm"))
        return;
    const float behind = float(voice.seconds) - position();
    const float allowed = number(1912) < kStep * 6.5f ? kStep * 0.6f : kStep * 3.5f;
    if (behind > allowed && behind < 20 && r32(scene + 1900) == 6)
    {
        ctx.r3.u64 = scene;
        __imp__sub_8235CD78(ctx, base);
    }
}
