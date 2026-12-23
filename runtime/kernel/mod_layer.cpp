// Project Vestroia - the active mods in the game (see mod_layer.h).
#include "mod_layer.h"
#include "archive_overlay.h"
#include "translation.h"
#include "../common.h"

#include "mods.h"
#include "vestroia.h"

#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

namespace rt
{
    extern std::filesystem::path g_gameRoot;
}

namespace rt::modlayer
{
    namespace fs = std::filesystem;
    namespace
    {
        struct File
        {
            fs::path path;
            std::string mod; // name, for the log
        };

        std::once_flag s_once;
        std::vector<vestroia::mods::Mod> s_active;
        std::map<std::string, File> s_files; // lowercase path under game\media -> the file of the last mod that has it

        constexpr uint64_t kMaxArchiveBytes = 768ull << 20; // room after kExtraBase, with the translation's share left

        void Load()
        {
            const fs::path root = g_gameRoot.parent_path();
            const auto settings = vestroia::LoadSettings();
            s_active = vestroia::mods::Active(root, settings.mods);
            if (s_active.empty())
            {
                if (!settings.mods.empty())
                    LOGW("Mods: none of the %zu active ones is in %s", settings.mods.size(), vestroia::mods::Folder(root).string().c_str());
                return;
            }
            for (const auto& m : s_active)
            {
                LOGI("Mods: %s%s%s (%s) - %zu files, %zu text files, %d HD pictures", m.name.c_str(), m.version.empty() ? "" : " ",
                     m.version.c_str(), vestroia::Narrow(m.folder).c_str(), m.files.size(), m.texts.size(), m.pictures);
                for (const std::string& f : m.files)
                    s_files[f] = { m.dir / "files" / fs::path(vestroia::Widen(f)), m.name };
            }
            for (const auto& c : vestroia::mods::Conflicts(s_active))
                LOGW("Mods: %s is in %zu mods, %s wins", c.file.c_str(), c.mods.size(), c.mods.back().c_str());
        }

        std::string ReadText(const fs::path& path)
        {
            std::ifstream f(path, std::ios::binary);
            std::stringstream s;
            s << f.rdbuf();
            return s.str();
        }

        // texts\<language>.txt -> the game's text file it changes; pt-BR is the Portuguese in the place of Swedish.
        std::string TextFile(const std::string& language)
        {
            return _stricmp(language.c_str(), "pt-BR") == 0 ? "font/common_Swedish.txb" : "font/common_" + language + ".txb";
        }
    }

    const std::vector<vestroia::mods::Mod>& Active()
    {
        std::call_once(s_once, Load);
        return s_active;
    }

    void Apply(archive::Builder& b)
    {
        if (Active().empty())
            return;

        // files\: entries of the archive. The game takes them unpacked; read from the mod's folder at the first read.
        uint32_t replaced = 0, loose = 0;
        uint64_t bytes = 0;
        for (const auto& [name, file] : s_files)
        {
            const auto entries = b.FindAll(name);
            std::error_code ec;
            if (entries.empty())
            {
                if (fs::exists(b.Media() / fs::path(vestroia::Widen(name)), ec))
                    loose++; // Redirect() answers it
                else
                    LOGW("Mods: %s (%s) is not a file of the game, left out", name.c_str(), file.mod.c_str());
                continue;
            }
            const uint64_t size = fs::file_size(file.path, ec);
            if (ec || size == 0 || size >= 256u << 20 || bytes + size > kMaxArchiveBytes)
            {
                LOGW("Mods: %s (%s) left out: %s", name.c_str(), file.mod.c_str(),
                     ec || size == 0 ? "cannot be read" : size >= 256u << 20 ? "larger than 256 MB" : "the mods replace more than 768 MB");
                continue;
            }
            bytes += size;
            const fs::path path = file.path;
            const std::string what = name + " (mod " + file.mod + ")";
            const uint32_t at = b.AddLater(uint32_t(size), what, [path, what] {
                std::ifstream f(path, std::ios::binary);
                std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                LOGI("Mods: %s read, %zu bytes", what.c_str(), data.size());
                return data; // a wrong size (file changed while the game runs) is padded or cut by the layer
            });
            for (const uint32_t entry : entries) // the same name more than once in the index: all of them
                b.Set(entry, at, uint32_t(size));
            replaced++;
        }

        // texts\: on top of the game's text file of that language (for pt-BR, on top of the translation).
        std::map<std::string, translation::Texts> texts; // text file -> texts, the later mod wins
        for (const auto& m : s_active)
            for (const std::string& language : m.texts)
            {
                const auto parsed = translation::ParseTexts(ReadText(m.dir / "texts" / fs::path(vestroia::Widen(language + ".txt"))));
                auto& into = texts[TextFile(language)];
                for (const auto& [key, text] : parsed)
                    into[key] = text;
            }
        for (const auto& [name, list] : texts)
        {
            const auto entry = b.Find(name);
            if (!entry)
            {
                LOGW("Mods: no text file %s in the game, its texts are left out", name.c_str());
                continue;
            }
            auto current = b.Current(*entry); // after the translation, for pt-BR
            if (current.size() >= 4 && current[0] == 0x0F && current[1] == 0xF5 && current[2] == 0x12 && current[3] == 0xEE)
                current = translation::Unpack(current);
            size_t used = 0;
            auto built = translation::BuildTextFile(current, list, &used);
            if (built.empty())
            {
                LOGW("Mods: %s is not in the expected format, its texts are left out", name.c_str());
                continue;
            }
            const uint32_t size = uint32_t(built.size()), at = b.Add(std::move(built));
            for (const uint32_t e : b.FindAll(name))
                b.Set(e, at, size);
            LOGI("Mods: %s - %zu texts changed (%zu in the mods)", name.c_str(), used, list.size());
        }
        LOGI("Mods: %u files of the archive and %u loose files replaced", replaced, loose);
    }

    fs::path Redirect(const fs::path& hostPath)
    {
        if (Active().empty())
            return hostPath;
        std::error_code ec;
        auto lower = [](std::wstring s) {
            for (wchar_t& c : s)
                c = c == L'\\' ? L'/' : wchar_t(towlower(c));
            return s;
        };
        const std::wstring media = lower((g_gameRoot / "media").lexically_normal().wstring()) + L"/";
        const std::wstring path = lower(hostPath.lexically_normal().wstring());
        if (!path.starts_with(media))
            return hostPath;
        const std::string key = vestroia::Narrow(path.substr(media.size()));
        const auto it = s_files.find(key);
        if (it == s_files.end() || !fs::is_regular_file(it->second.path, ec))
            return hostPath;
        static std::once_flag s_logged; // one line per file would be too many for voices; the first one shows it works
        std::call_once(s_logged, [&] { LOGI("Mods: loose file %s from %s", key.c_str(), it->second.mod.c_str()); });
        return it->second.path;
    }
}
