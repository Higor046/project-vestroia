// Project Vestroia - achievements in the game (see game_achievements.h).
#include "../common.h"
#include "../loader.h"
#include "game_achievements.h"
#include "../gpu/achievement_toast.h"
#include "../gpu/subtitle_overlay.h"

#include <atomic>
#include <ctime>
#include <mutex>
#include <thread>

namespace rt
{
    void LogFlush();
}

namespace rt::achievements
{
    namespace va = vestroia::achievements;
    namespace
    {
        va::Catalog s_catalog;
        va::Unlocked s_unlocked;
        std::mutex s_mutex; // s_unlocked and its file
        std::filesystem::path s_userRoot;
        va::Atlas s_atlas;
        std::atomic<bool> s_atlasReady{ false };
    }

    void Init(const std::filesystem::path& userRoot)
    {
        s_userRoot = userRoot;
        s_unlocked = va::LoadUnlocked(userRoot);
        // Resource table of the XEX: { name[8], address, size }; the achievements are in the one with an "XDBF" file.
        uint32_t table = FindXexHeaderField(g_module.xexHeader, 0x000002FF);
        for (uint32_t i = 0, n = table ? (r32(table) - 4) / 16 : 0; i < n && s_catalog.items.empty(); i++)
        {
            uint32_t address = r32(table + 4 + i * 16 + 8), size = r32(table + 4 + i * 16 + 12);
            if (size < 24 || r32(address) != 0x58444246)
                continue;
            const uint8_t* data = g2h<const uint8_t>(address);
            if (va::Parse(data, size, s_catalog) && !va::SaveCatalog(userRoot, data, size))
                LOGW("Achievements: could not write the list for the launcher");
        }
        if (s_catalog.items.empty())
        {
            LOGW("Achievements: no list found in default.xex");
            return;
        }
        int count = 0;
        for (auto& item : s_catalog.items)
            count += s_unlocked.count(item.id) ? 1 : 0;
        LOGI("Achievements: %zu in the game (%d G), %d unlocked", s_catalog.items.size(), s_catalog.points, count);
        std::thread([] {
            s_atlas = va::BuildAtlas(s_catalog);
            s_atlasReady = true;
        }).detach();
        gpu::toast::Init();
        gpu::subtitle::Init();
    }

    void OnWriteAchievements(uint32_t buffer, uint32_t length)
    {
        if (!buffer || length < 8)
            return;
        uint32_t count = r32(buffer), list = r32(buffer + 4);
        if (!list || count > 256)
        {
            LOGW("Achievements: unexpected request (%u entries at %08X)", count, list);
            return;
        }
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t user = r32(list + i * 8), id = r32(list + i * 8 + 4);
            const va::Item* item = s_catalog.Find(id);
            bool added = false, saved = true;
            if (item)
            {
                std::lock_guard lock(s_mutex);
                added = s_unlocked.emplace(id, int64_t(time(nullptr))).second;
                if (added)
                    saved = va::SaveUnlocked(s_userRoot, s_unlocked);
            }
            LOGI("Achievements: the game reports %u (user %u): %s", id, user, !item ? "not in the list" : added ? "UNLOCKED" : "already unlocked");
            if (!saved)
                LOGW("Achievements: could not write %s", "userdata/achievements/unlocked.tsv");
            if (added)
                gpu::toast::Push(id);
        }
        LogFlush();
    }

    const va::Catalog& GetCatalog() { return s_catalog; }

    va::Unlocked GetUnlocked()
    {
        std::lock_guard lock(s_mutex);
        return s_unlocked;
    }

    const va::Atlas* GetAtlas() { return s_atlasReady ? &s_atlas : nullptr; }
}
