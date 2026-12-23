#include "mods.h"
#include "vestroia.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>

namespace vestroia::mods
{
    namespace
    {
        std::string Trim(std::string s)
        {
            const auto first = s.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
                return {};
            return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
        }

        std::string Lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(tolower(c)); });
            return s;
        }

        // key=value lines; [sections], ';' and '#' lines are ignored. UTF-8, with or without the BOM.
        std::map<std::string, std::string> ReadIni(const fs::path& path)
        {
            std::map<std::string, std::string> out;
            std::ifstream f(path, std::ios::binary);
            std::string line;
            bool first = true;
            while (std::getline(f, line))
            {
                if (first && line.size() >= 3 && line.compare(0, 3, "\xEF\xBB\xBF") == 0)
                    line.erase(0, 3);
                first = false;
                line = Trim(line);
                if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[')
                    continue;
                const auto eq = line.find('=');
                if (eq != std::string::npos)
                    out[Lower(Trim(line.substr(0, eq)))] = Trim(line.substr(eq + 1));
            }
            return out;
        }

        Mod Read(const fs::path& dir)
        {
            Mod m;
            m.dir = dir;
            m.folder = dir.filename().wstring();
            auto ini = ReadIni(dir / "mod.ini");
            m.name = ini["name"].empty() ? Narrow(m.folder) : ini["name"];
            m.author = ini["author"];
            m.version = ini["version"];
            m.description = ini["description"];
            m.link = ini["link"];
            std::error_code ec;
            const fs::path files = dir / "files";
            if (fs::is_directory(files, ec))
                for (auto it = fs::recursive_directory_iterator(files, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
                    if (it->is_regular_file(ec))
                        m.files.push_back(Lower(Narrow(fs::relative(it->path(), files, ec).generic_wstring())));
            std::sort(m.files.begin(), m.files.end());
            const fs::path texts = dir / "texts";
            if (fs::is_directory(texts, ec))
                for (const auto& e : fs::directory_iterator(texts, ec))
                    if (e.is_regular_file(ec) && e.path().extension() == ".txt")
                        m.texts.push_back(Narrow(e.path().stem().wstring()));
            const fs::path hd = dir / "hd";
            if (fs::is_directory(hd, ec))
                for (auto it = fs::recursive_directory_iterator(hd, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
                    if (it->is_regular_file(ec) && it->path().extension() == ".png" && it->path().parent_path().filename() == "original")
                        m.pictures++;
            return m;
        }
    }

    fs::path Folder(const fs::path& root) { return root / "mods"; }

    std::vector<Mod> List(const fs::path& root)
    {
        std::vector<Mod> out;
        std::error_code ec;
        const fs::path folder = Folder(root);
        if (root.empty() || !fs::is_directory(folder, ec))
            return out;
        for (const auto& e : fs::directory_iterator(folder, ec))
            if (const std::wstring name = e.path().filename().wstring(); e.is_directory(ec) && name[0] != L'_' && name[0] != L'.')
                out.push_back(Read(e.path()));
        std::sort(out.begin(), out.end(), [](const Mod& a, const Mod& b) { return _wcsicmp(a.folder.c_str(), b.folder.c_str()) < 0; });
        return out;
    }

    std::vector<Mod> Active(const fs::path& root, const std::vector<std::wstring>& order)
    {
        std::vector<Mod> out;
        std::error_code ec;
        if (root.empty())
            return out;
        for (const std::wstring& folder : order)
        {
            const fs::path dir = Folder(root) / folder;
            if (!folder.empty() && folder.find_first_of(L"\\/:") == std::wstring::npos && fs::is_directory(dir, ec))
                out.push_back(Read(dir));
        }
        return out;
    }

    std::vector<Conflict> Conflicts(const std::vector<Mod>& active)
    {
        std::map<std::string, std::vector<std::string>> owners;
        for (const Mod& m : active)
            for (const std::string& f : m.files)
                owners[f].push_back(m.name);
        std::vector<Conflict> out;
        for (auto& [file, mods] : owners)
            if (mods.size() > 1)
                out.push_back({ file, std::move(mods) });
        return out;
    }

    std::vector<std::wstring> SplitActive(const std::wstring& value)
    {
        std::vector<std::wstring> out;
        std::wstringstream s(value);
        std::wstring item;
        while (std::getline(s, item, L'|'))
            if (!item.empty() && std::find(out.begin(), out.end(), item) == out.end())
                out.push_back(item);
        return out;
    }

    std::wstring JoinActive(const std::vector<std::wstring>& folders)
    {
        std::wstring out;
        for (const std::wstring& f : folders)
            out += (out.empty() ? L"" : L"|") + f;
        return out;
    }
}
