// Bug report zip: newest log (+ crash dump), VERSION.txt, settings.ini, the player's description and
// optionally the saves, written to the Desktop. Built in memory with miniz (paths stay Unicode-safe).
#include "vestroia.h"

#include <algorithm>
#include <cstdio>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>

#include "miniz.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace vestroia
{
    namespace
    {
        bool ReadWhole(const fs::path& path, std::vector<uint8_t>& out)
        {
            FILE* f = _wfopen(path.c_str(), L"rb");
            if (!f)
                return false;
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            out.resize(n > 0 ? size_t(n) : 0);
            bool ok = out.empty() || fread(out.data(), 1, out.size(), f) == out.size();
            fclose(f);
            return ok;
        }

        fs::path Desktop()
        {
            PWSTR path = nullptr;
            fs::path result;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &path)))
                result = path;
            CoTaskMemFree(path);
            return result.empty() ? ExeDir() : result;
        }
    }

    ReportResult BuildReport(const fs::path& root, const std::string& description, bool includeSaves)
    {
        ReportResult r;
        std::error_code ec;
        mz_zip_archive zip = {};
        if (!mz_zip_writer_init_heap(&zip, 0, 1u << 20))
        {
            r.error = "zip init failed";
            return r;
        }
        auto add = [&](const std::string& name, const void* data, size_t size) {
            if (mz_zip_writer_add_mem(&zip, name.c_str(), data, size, MZ_BEST_COMPRESSION))
                r.files++;
        };
        auto addFile = [&](const std::string& name, const fs::path& path) {
            std::vector<uint8_t> data;
            if (ReadWhole(path, data))
                add(name, data.data(), data.size());
        };

        // Description first (what the player saw), then the newest log and its dump.
        SYSTEMTIME st;
        GetLocalTime(&st);
        char stamp[32];
        snprintf(stamp, sizeof(stamp), "%04u-%02u-%02u_%02u-%02u-%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        std::string text = std::string("Project Vestroia - ") + T("relatório de problema", "problem report") + " " + stamp + "\r\n\r\n" + description + "\r\n";
        add("descricao.txt", text.data(), text.size());

        std::vector<fs::path> logs;
        for (auto& e : fs::directory_iterator(root / "logs", ec))
            if (e.path().extension() == ".log" && e.path().filename().string().rfind("bakugan_", 0) == 0)
                logs.push_back(e.path());
        std::sort(logs.begin(), logs.end());
        if (!logs.empty())
        {
            const fs::path& newest = logs.back();
            addFile("logs/" + newest.filename().string(), newest);
            fs::path dump = newest;
            dump.replace_extension(".dmp");
            if (fs::exists(dump, ec))
                addFile("logs/" + dump.filename().string(), dump);
            // The previous run too: the problem is often "the last time I played".
            if (logs.size() > 1)
                addFile("logs/" + logs[logs.size() - 2].filename().string(), logs[logs.size() - 2]);
        }
        else if (fs::exists(root / "bakugan.log", ec))
            addFile("bakugan.log", root / "bakugan.log");

        for (const fs::path& extra : { ExeDir() / "VERSION.txt", SettingsPath() })
            if (fs::exists(extra, ec))
                addFile(extra.filename().string(), extra);

        if (includeSaves)
        {
            fs::path saves = root / "userdata" / "content";
            for (auto& e : fs::recursive_directory_iterator(saves, ec))
                if (e.is_regular_file(ec) && e.file_size(ec) <= (16u << 20))
                    addFile("userdata/content/" + fs::relative(e.path(), saves, ec).generic_string(), e.path());
        }

        void* buffer = nullptr;
        size_t size = 0;
        if (!mz_zip_writer_finalize_heap_archive(&zip, &buffer, &size))
        {
            mz_zip_writer_end(&zip);
            r.error = "zip finalize failed";
            return r;
        }
        r.zip = Desktop() / (std::string("Vestroia-") + T("relatorio-", "report-") + stamp + ".zip");
        FILE* f = _wfopen(r.zip.c_str(), L"wb");
        if (!f || fwrite(buffer, 1, size, f) != size)
            r.error = "cannot write " + r.zip.string();
        if (f)
            fclose(f);
        mz_free(buffer); // finalize_heap_archive hands the buffer over to us
        mz_zip_writer_end(&zip);
        return r;
    }
}
