// See cloud.h.
#include "cloud.h"
#include "achievements.h"
#include "google_auth.h"
#include "http.h"
#include "vestroia.h"

#include <windows.h>
#include <bcrypt.h>
#include <tlhelp32.h>

#include "miniz.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>

namespace vestroia::cloud
{
    namespace
    {
        constexpr size_t kMaxFile = 16u << 20, kMaxPackage = 64u << 20, kMaxFiles = 256;
        constexpr size_t kBackups = 10;
        constexpr int kFormat = 1;

        std::mutex g_mutex;
        Status g_status; // g_mutex
        std::atomic<bool> g_cancel{ false };

        using Data = std::string;
        struct File
        {
            std::string name; // under userdata\, '/' separators
            Data data;
        };

        // ---- small helpers ----
        std::string Hex(const uint8_t* p, size_t n)
        {
            static const char* digits = "0123456789abcdef";
            std::string s;
            for (size_t i = 0; i < n; i++)
                s += digits[p[i] >> 4], s += digits[p[i] & 15];
            return s;
        }

        std::string Sha256(const std::string& data)
        {
            uint8_t digest[32] = {};
            BCRYPT_ALG_HANDLE alg = nullptr;
            if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
                return {};
            BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), ULONG(data.size()), digest, sizeof(digest));
            BCryptCloseAlgorithmProvider(alg, 0);
            return Hex(digest, sizeof(digest));
        }

        std::string RandomHex(size_t bytes)
        {
            uint8_t v[16] = {};
            BCryptGenRandom(nullptr, v, ULONG(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            return Hex(v, bytes);
        }

        enum class Read { Ok, Missing, Error };
        Read ReadFile(const fs::path& path, Data& out, size_t max)
        {
            out.clear();
            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE)
            {
                DWORD e = GetLastError();
                return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? Read::Missing : Read::Error;
            }
            LARGE_INTEGER size = {};
            bool ok = GetFileSizeEx(h, &size) && size.QuadPart >= 0 && uint64_t(size.QuadPart) <= max;
            if (ok)
            {
                out.resize(size_t(size.QuadPart));
                DWORD n = 0;
                ok = out.empty() || (::ReadFile(h, out.data(), DWORD(out.size()), &n, nullptr) && n == out.size());
            }
            CloseHandle(h);
            return ok ? Read::Ok : Read::Error;
        }

        bool WriteFile(const fs::path& path, const Data& data)
        {
            std::error_code ec;
            fs::create_directories(path.parent_path(), ec);
            fs::path temp = path;
            temp += L".tmp";
            HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return false;
            DWORD n = 0;
            bool ok = (data.empty() || (::WriteFile(h, data.data(), DWORD(data.size()), &n, nullptr) && n == data.size())) && FlushFileBuffers(h);
            CloseHandle(h);
            ok = ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
            if (!ok)
                DeleteFileW(temp.c_str());
            return ok;
        }

        int64_t TimeOf(const fs::path& path)
        {
            WIN32_FILE_ATTRIBUTE_DATA a = {};
            if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a))
                return 0;
            int64_t t = int64_t(uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32 | a.ftLastWriteTime.dwLowDateTime);
            return t / 10000000 - 11644473600;
        }

        void SetTimeOf(const fs::path& path, int64_t time)
        {
            if (time <= 0)
                return;
            HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return;
            uint64_t t = uint64_t(time + 11644473600) * 10000000;
            FILETIME ft = { DWORD(t), DWORD(t >> 32) };
            SetFileTime(h, nullptr, nullptr, &ft);
            CloseHandle(h);
        }

        std::string Stamp(int64_t time)
        {
            time_t t = time_t(time);
            tm local = {};
            localtime_s(&local, &t);
            char text[32];
            strftime(text, sizeof(text), "%Y-%m-%d_%H-%M-%S", &local);
            return text;
        }

        std::string PcName()
        {
            wchar_t name[256] = {};
            DWORD n = 256;
            if (google::Testing() && GetEnvironmentVariableW(L"VESTROIA_CLOUD_TEST_PC", name, 256))
                return Narrow(name);
            if (!GetComputerNameExW(ComputerNameDnsHostname, name, &n) || !*name)
                return "PC";
            std::string s = Narrow(name);
            while (s.size() > 60)
            {
                while (!s.empty() && (s.back() & 0xC0) == 0x80) // whole UTF-8 characters
                    s.pop_back();
                if (!s.empty())
                    s.pop_back();
            }
            return s;
        }

        std::string FileSafe(const std::string& s)
        {
            std::string out;
            for (char c : s)
                out += strchr("\\/:*?\"<>|", c) || static_cast<unsigned char>(c) < 0x20 ? '_' : c;
            return out;
        }

        bool GameRunning()
        {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap == INVALID_HANDLE_VALUE)
                return true;
            PROCESSENTRY32W e = { sizeof(e) };
            bool found = false;
            for (BOOL ok = Process32FirstW(snap, &e); ok && !found; ok = Process32NextW(snap, &e))
                found = _wcsicmp(e.szExeFile, L"Bakugan.exe") == 0;
            CloseHandle(snap);
            return found;
        }

        fs::path Folder(const fs::path& root) { return root / "userdata" / "cloud"; }

        void Log(const fs::path& root, const std::string& text)
        {
            fs::path path = Folder(root) / "log.txt";
            std::error_code ec;
            fs::create_directories(path.parent_path(), ec);
            auto size = fs::file_size(path, ec);
            if (!ec && size > 200000)
                MoveFileExW(path.c_str(), (Folder(root) / "log.old.txt").c_str(), MOVEFILE_REPLACE_EXISTING);
            if (FILE* f = _wfopen(path.c_str(), L"ab"))
            {
                fprintf(f, "%s [%lu] %s\r\n", Stamp(time(nullptr)).c_str(), GetCurrentProcessId(), text.c_str());
                fclose(f);
            }
        }

        // ---- state.txt ----
        struct State
        {
            std::string device;  // random, names this install in the Drive
            std::string account; // hash of the account `base` belongs to
            Package base;
            int64_t lastSync = 0;
            std::string achievements;        // hash of the list here after the last sync
            std::vector<std::string> merged; // hashes of the other PCs' lists already added to it
        };

        std::vector<std::string> Split(const std::string& s)
        {
            std::vector<std::string> list;
            for (size_t at = 0; at < s.size();)
            {
                size_t end = std::min(s.find(',', at), s.size());
                if (end > at)
                    list.push_back(s.substr(at, end - at));
                at = end + 1;
            }
            return list;
        }

        std::string Join(const std::vector<std::string>& list)
        {
            std::string s;
            for (auto& v : list)
                s += (s.empty() ? "" : ",") + v;
            return s;
        }

        State LoadState(const fs::path& root)
        {
            State st;
            Data text;
            if (ReadFile(Folder(root) / "state.txt", text, 1u << 20) == Read::Ok)
                for (size_t at = 0; at < text.size();)
                {
                    size_t end = std::min(text.find('\n', at), text.size());
                    std::string line = text.substr(at, end - at);
                    at = end + 1;
                    size_t eq = line.find('=');
                    if (eq == std::string::npos)
                        continue;
                    std::string key = line.substr(0, eq), value = line.substr(eq + 1);
                    if (key == "device") st.device = value;
                    else if (key == "account") st.account = value;
                    else if (key == "rev") st.base.rev = value;
                    else if (key == "hash") st.base.hash = value;
                    else if (key == "ancestors") st.base.ancestors = Split(value);
                    else if (key == "last_sync") st.lastSync = strtoll(value.c_str(), nullptr, 10);
                    else if (key == "achievements") st.achievements = value;
                    else if (key == "merged") st.merged = Split(value);
                }
            if (st.device.empty())
                st.device = RandomHex(4);
            return st;
        }

        bool SaveState(const fs::path& root, const State& st)
        {
            return WriteFile(Folder(root) / "state.txt",
                             "device=" + st.device + "\naccount=" + st.account + "\nrev=" + st.base.rev + "\nhash=" + st.base.hash + "\nancestors=" + Join(st.base.ancestors) +
                                 "\nlast_sync=" + std::to_string(st.lastSync) + "\nachievements=" + st.achievements + "\nmerged=" + Join(st.merged) + "\n");
        }

        // ---- the save of this PC ----
        struct Snapshot
        {
            std::vector<File> files;
            std::string hash; // "" = there is no usable save
            int64_t time = 0;
            bool damaged = false; // something is there, but it is not a save of the game
        };

        std::string ContentHash(std::vector<File>& files)
        {
            std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.name < b.name; });
            std::string text;
            for (const File& f : files)
                text += f.name + "\n" + Sha256(f.data) + "\n";
            return Sha256(text);
        }

        // The game's save file starts with "BKN\0"; its own size is at offset 8 (big-endian), so a cut file shows.
        bool GoodSave(const Data& d)
        {
            if (d.size() < 1024 || d.compare(0, 4, std::string("BKN\0", 4)) != 0)
                return false;
            uint32_t size = 0;
            for (int i = 8; i < 12; i++)
                size = size << 8 | uint8_t(d[i]);
            return size >= 1024 && size <= d.size();
        }

        bool HasSave(const std::vector<File>& files, bool& damaged)
        {
            bool found = false;
            for (const File& f : files)
            {
                size_t slash = f.name.rfind('/');
                if (f.name.compare(slash == std::string::npos ? 0 : slash + 1, std::string::npos, "savegame.txt") != 0)
                    continue;
                if (GoodSave(f.data))
                    found = true;
                else
                    damaged = true;
            }
            return found && !damaged;
        }

        // False: something could not be read (never to be taken for "no save").
        bool TakeSnapshot(const fs::path& root, Snapshot& s, std::string& error)
        {
            s = {};
            error = T("não foi possível ler o save deste PC", "could not read the save on this PC");
            const fs::path userdata = root / "userdata", content = userdata / "content";
            std::error_code ec;
            size_t total = 0;
            auto add = [&](const fs::path& path, const std::string& name) {
                File f{ name, {} };
                Read r = ReadFile(path, f.data, kMaxFile);
                if (r == Read::Missing)
                    return true;
                total += f.data.size();
                if (r != Read::Ok || total > kMaxPackage || s.files.size() >= kMaxFiles)
                    return false;
                s.time = std::max(s.time, TimeOf(path));
                s.files.push_back(std::move(f));
                return true;
            };
            if (fs::exists(content, ec))
            {
                fs::recursive_directory_iterator it(content, ec), end;
                for (; !ec && it != end; it.increment(ec))
                {
                    std::error_code ignored;
                    if (it->is_regular_file(ignored) && !add(it->path(), "content/" + Narrow(it->path().lexically_relative(content).generic_wstring())))
                        return false;
                }
            }
            if (ec)
                return false;
            if (HasSave(s.files, s.damaged))
            {
                if (!add(userdata / "profile_settings.bin", "profile_settings.bin"))
                    return false;
                s.hash = ContentHash(s.files);
            }
            else if (!s.files.empty())
                add(userdata / "profile_settings.bin", "profile_settings.bin"); // goes into the copy kept before replacing it
            error.clear();
            return true;
        }

        // ---- package: a zip with the files and vestroia.json ----
        bool SafeName(const std::string& name)
        {
            const std::string around = "/" + name + "/";
            if (name.empty() || name.size() > 200 || name.find_first_of("\\:*?\"<>|") != std::string::npos || around.find("//") != std::string::npos ||
                around.find("/../") != std::string::npos || around.find("/./") != std::string::npos)
                return false;
            for (unsigned char c : name)
                if (c < 0x20)
                    return false;
            return name.rfind("content/", 0) == 0 || name == "profile_settings.bin";
        }

        bool Pack(const Snapshot& s, const std::string& pc, Data& out)
        {
            mz_zip_archive zip = {};
            if (!mz_zip_writer_init_heap(&zip, 0, 1u << 18))
                return false;
            std::string info = "{\"format\":" + std::to_string(kFormat) + ",\"hash\":" + json::Quote(s.hash) + ",\"pc\":" + json::Quote(pc) + ",\"time\":" +
                               std::to_string(s.time) + "}";
            bool ok = mz_zip_writer_add_mem(&zip, "vestroia.json", info.data(), info.size(), mz_uint(MZ_BEST_COMPRESSION));
            for (const File& f : s.files)
                ok = ok && mz_zip_writer_add_mem(&zip, f.name.c_str(), f.data.data(), f.data.size(), mz_uint(MZ_BEST_COMPRESSION));
            void* buffer = nullptr;
            size_t size = 0;
            ok = ok && mz_zip_writer_finalize_heap_archive(&zip, &buffer, &size);
            if (ok)
                out.assign(static_cast<char*>(buffer), size);
            mz_free(buffer);
            mz_zip_writer_end(&zip);
            return ok;
        }

        bool Unpack(const Data& package, Snapshot& s, std::string& pc)
        {
            s = {};
            mz_zip_archive zip = {};
            if (!mz_zip_reader_init_mem(&zip, package.data(), package.size(), 0))
                return false;
            size_t total = 0;
            std::string info;
            mz_uint count = mz_zip_reader_get_num_files(&zip);
            bool ok = count > 0 && count <= kMaxFiles + 1;
            for (mz_uint i = 0; ok && i < count; i++)
            {
                mz_zip_archive_file_stat st;
                ok = mz_zip_reader_file_stat(&zip, i, &st) && !st.m_is_directory && st.m_uncomp_size <= kMaxFile;
                if (!ok || (total += size_t(st.m_uncomp_size)) > kMaxPackage)
                {
                    ok = false;
                    break;
                }
                std::string name = st.m_filename;
                Data data(size_t(st.m_uncomp_size), '\0');
                ok = data.empty() || mz_zip_reader_extract_to_mem(&zip, i, data.data(), data.size(), 0);
                if (ok && name == "vestroia.json")
                    info = data;
                else if (ok)
                {
                    ok = SafeName(name);
                    for (const File& f : s.files)
                        ok = ok && _stricmp(f.name.c_str(), name.c_str()) != 0;
                    s.files.push_back({ name, std::move(data) });
                }
            }
            mz_zip_reader_end(&zip);
            json::Value v;
            if (!ok || !json::Parse(info, v) || v["format"].number != kFormat)
                return false;
            s.hash = ContentHash(s.files);
            s.time = int64_t(std::clamp(v["time"].number, 0.0, 1e11));
            pc = v.Text("pc");
            return v.Text("hash").empty() || v.Text("hash") == s.hash; // empty: a copy of something that was not a usable save
        }

        // ---- copies kept on this PC ----
        fs::path BackupFolder(const fs::path& root) { return Folder(root) / "backup"; }

        bool KeepCopy(const fs::path& root, const Data& package, const std::string& pc)
        {
            std::string base = Stamp(time(nullptr)) + "_" + FileSafe(pc), name = base;
            std::error_code ec;
            for (int i = 2; fs::exists(BackupFolder(root) / Widen(name + ".zip"), ec); i++)
                name = base + "_" + std::to_string(i);
            // The same save again: its copy becomes the newest one, so that repeats do not push the others out.
            Snapshot kept;
            std::string from;
            if (Unpack(package, kept, from))
                for (const Backup& b : Backups(root))
                    if (b.hash == kept.hash)
                    {
                        fs::rename(b.file, BackupFolder(root) / Widen(name + ".zip"), ec);
                        if (!ec)
                            return true;
                    }
            if (!WriteFile(BackupFolder(root) / Widen(name + ".zip"), package))
                return false;
            std::vector<Backup> all = Backups(root);
            for (size_t i = kBackups; i < all.size(); i++)
                fs::remove(all[i].file, ec);
            return true;
        }

        bool KeepLocal(const fs::path& root, const Snapshot& s)
        {
            Data package;
            return s.files.empty() || (Pack(s, PcName(), package) && KeepCopy(root, package, PcName()));
        }

        constexpr const wchar_t* kReplaced[] = { L"content", L"profile_settings.bin" };

        // A replacement that was cut in the middle (power, crash): what was there comes back.
        void Recover(const fs::path& root)
        {
            const fs::path userdata = root / "userdata", old = Folder(root) / "old";
            std::error_code ec;
            fs::remove_all(Folder(root) / "incoming", ec);
            if (!fs::exists(old, ec))
                return;
            bool content = fs::exists(userdata / "content", ec);
            for (const wchar_t* name : kReplaced)
                if (!content && fs::exists(old / name, ec)) // the new save had not arrived: everything goes back
                {
                    fs::remove_all(userdata / name, ec);
                    if (!MoveFileExW((old / name).c_str(), (userdata / name).c_str(), 0))
                        throw std::runtime_error("recover");
                    Log(root, "recovered the save of an interrupted replacement");
                }
            fs::remove_all(old, ec);
        }

        // The save here becomes `next`; the one that was here is kept as a copy first.
        bool Replace(const fs::path& root, const Snapshot& now, const Snapshot& next, std::string& error)
        {
            const fs::path userdata = root / "userdata", incoming = Folder(root) / "incoming", old = Folder(root) / "old";
            std::error_code ec;
            error = T("não foi possível gravar o save neste PC", "could not write the save on this PC");
            if (!KeepLocal(root, now))
                return false;
            fs::remove_all(incoming, ec);
            for (const File& f : next.files)
            {
                fs::path path = incoming / fs::path(Widen(f.name)).make_preferred();
                if (!WriteFile(path, f.data))
                {
                    fs::remove_all(incoming, ec);
                    return false;
                }
                SetTimeOf(path, next.time);
            }
            SwapLock lock;
            if (!lock.held || g_cancel || GameRunning())
            {
                fs::remove_all(incoming, ec);
                error = g_cancel ? "" : T("o jogo foi aberto", "the game was opened");
                return false;
            }
            fs::remove_all(old, ec);
            fs::create_directories(old, ec);
            bool ok = true;
            for (int i = 1; i >= 0 && ok; i--) // content last out, first in (Recover looks at it)
                if (fs::exists(userdata / kReplaced[i], ec))
                    ok = MoveFileExW((userdata / kReplaced[i]).c_str(), (old / kReplaced[i]).c_str(), 0) != FALSE;
            for (int i = 1; i >= 0 && ok; i--)
                if (fs::exists(incoming / kReplaced[i], ec))
                    ok = MoveFileExW((incoming / kReplaced[i]).c_str(), (userdata / kReplaced[i]).c_str(), 0) != FALSE;
            bool back = true;
            if (!ok)
                for (const wchar_t* name : kReplaced)
                    if (fs::exists(old / name, ec))
                    {
                        fs::remove_all(userdata / name, ec);
                        back &= MoveFileExW((old / name).c_str(), (userdata / name).c_str(), 0) != FALSE;
                    }
            if (ok || back)
                fs::remove_all(old, ec);
            fs::remove_all(incoming, ec);
            if (ok)
                error.clear();
            return ok;
        }

        // ---- Drive ----
        struct Stop // thrown by the calls below: the sync ends here
        {
            Result result;
            std::string error;
        };

        void CheckCancel()
        {
            if (g_cancel)
                throw Stop{ Result::Cancelled, {} };
        }

        // Sends with the player's token. Renews it once when refused, tries again when the network or Google stumbles.
        // Returns a 2xx answer with its whole body, or a 404; anything else ends the sync.
        http::Response Call(http::Request q)
        {
            std::string token, error;
            bool renew = false, renewed = false;
            const auto headers = q.headers;
            for (int attempt = 0;; attempt++)
            {
                CheckCancel();
                switch (google::AccessToken(token, renew, error))
                {
                case google::Token::SignedOut: throw Stop{ Result::SignedOut, {} };
                case google::Token::Offline: throw Stop{ Result::Offline, {} };
                case google::Token::Failed: throw Stop{ Result::Failed, error };
                case google::Token::Ok: break;
                }
                renew = false;
                q.headers = headers;
                q.headers.push_back({ "Authorization", "Bearer " + token });
                CheckCancel();
                http::Response r = http::Send(q);
                const bool success = r.status >= 200 && r.status < 300;
                if ((success && r.complete) || r.status == 404)
                    return r;
                if (r.status == 401 && !renewed)
                {
                    renew = renewed = true;
                    continue;
                }
                json::Value v;
                json::Parse(r.body, v);
                std::string reason, message = v["error"].Text("message").substr(0, 160);
                if (!v["error"]["errors"].items.empty())
                    reason = v["error"]["errors"].items[0].Text("reason");
                const bool network = r.status == 0 || success; // success: cut in the middle, or larger than allowed
                if (attempt < 3 && (network || r.status == 429 || r.status >= 500 || (r.status == 403 && (reason == "rateLimitExceeded" || reason == "userRateLimitExceeded"))))
                {
                    for (int i = 0; i < (5 << attempt) && !g_cancel; i++)
                        Sleep(100);
                    continue;
                }
                if (network)
                    throw Stop{ Result::Offline, {} };
                if (reason == "storageQuotaExceeded")
                    throw Stop{ Result::Failed, T("o seu Google Drive está cheio", "your Google Drive is full") };
                throw Stop{ Result::Failed, "Google Drive: HTTP " + std::to_string(r.status) + (message.empty() ? "" : " (" + message + ")") };
            }
        }

        struct Entry
        {
            std::string id, kind, hash, device;
            int64_t created = 0;
            Package package; // kind "save"
        };

        int64_t ParseTime(const std::string& s) // "2026-12-16T15:29:25.123Z" -> ms
        {
            int y, mo, d, h, mi, sec, ms = 0;
            if (sscanf_s(s.c_str(), "%d-%d-%dT%d:%d:%d.%d", &y, &mo, &d, &h, &mi, &sec, &ms) < 6)
                return 0;
            tm t = {};
            t.tm_year = y - 1900, t.tm_mon = mo - 1, t.tm_mday = d, t.tm_hour = h, t.tm_min = mi, t.tm_sec = sec;
            return int64_t(_mkgmtime(&t)) * 1000 + ms;
        }

        [[noreturn]] void Unexpected() { throw Stop{ Result::Failed, T("resposta inesperada do Google Drive", "unexpected answer from Google Drive") }; }

        std::vector<Entry> List()
        {
            std::vector<Entry> list;
            std::string page;
            for (int i = 0; i < 20; i++)
            {
                http::Request q;
                q.url = google::ApiUrl("/drive/v3/files?pageSize=1000&spaces=drive&fields=") + http::UrlEncode("nextPageToken,files(id,createdTime,appProperties)") +
                        "&q=" + http::UrlEncode("trashed = false and appProperties has { key='vestroia' and value='1' }") +
                        (page.empty() ? "" : "&pageToken=" + http::UrlEncode(page));
                q.maxBytes = 8u << 20;
                json::Value v;
                http::Response r = Call(q);
                if (r.status == 404 || !json::Parse(r.body, v) || v["files"].type != json::Value::Type::Array)
                    Unexpected();
                for (const json::Value& f : v["files"].items)
                {
                    const json::Value& p = f["appProperties"];
                    if (atoi(p.Text("v").c_str()) > kFormat)
                        throw Stop{ Result::Failed, T("os saves no Drive são de uma versão mais nova do launcher; atualize este", "the saves in the Drive are from a newer launcher; update this one") };
                    Entry e;
                    e.id = f.Text("id"), e.kind = p.Text("kind"), e.hash = p.Text("hash"), e.device = p.Text("device");
                    e.created = ParseTime(f.Text("createdTime"));
                    if (e.id.empty())
                        continue;
                    if (e.kind == "save")
                    {
                        Package& k = e.package;
                        k.rev = p.Text("rev"), k.hash = e.hash, k.pc = p.Text("pc"), k.time = strtoll(p.Text("time").c_str(), nullptr, 10);
                        k.created = e.created, k.fileId = e.id;
                        for (int a = 0; a < 5; a++)
                            for (const std::string& rev : Split(p.Text(("anc" + std::to_string(a)).c_str())))
                                k.ancestors.push_back(rev);
                        bool skip = k.rev.empty() || k.hash.empty();
                        for (const Entry& other : list)
                            skip |= other.kind == "save" && other.package.rev == k.rev; // one upload that arrived twice
                        if (skip)
                            continue;
                    }
                    list.push_back(std::move(e));
                }
                page = v.Text("nextPageToken");
                if (page.empty())
                    return list;
            }
            throw Stop{ Result::Failed, T("arquivos demais no Google Drive", "too many files in Google Drive") };
        }

        Data Download(const std::string& id, size_t max)
        {
            http::Request q;
            q.url = google::ApiUrl("/drive/v3/files/") + http::UrlEncode(id) + "?alt=media";
            q.maxBytes = max;
            http::Response r = Call(q);
            if (r.status == 404)
                throw Stop{ Result::Failed, T("um arquivo sumiu do Google Drive; sincronize de novo", "a file is gone from Google Drive; sync again") };
            return r.body;
        }

        using Properties = std::vector<std::pair<std::string, std::string>>;
        std::string Metadata(const std::string& name, const Properties& properties, const std::string& parent, const char* mime)
        {
            std::string s = "{";
            if (!name.empty())
                s += "\"name\":" + json::Quote(name) + ",";
            if (!parent.empty())
                s += "\"parents\":[" + json::Quote(parent) + "],";
            if (mime)
                s += "\"mimeType\":" + json::Quote(mime) + ",";
            s += "\"appProperties\":{\"vestroia\":\"1\",\"v\":\"" + std::to_string(kFormat) + "\"";
            for (auto& [key, value] : properties)
                s += "," + json::Quote(key) + ":" + json::Quote(value);
            return s + "}}";
        }

        // Creates a file, or replaces the content of `id`. Returns its id, "" if `id` (or the folder) is gone.
        std::string SendFile(const std::string& id, const std::string& metadata, const Data& data, const char* mime)
        {
            std::string boundary = "vestroia" + RandomHex(12);
            http::Request q;
            q.method = id.empty() ? "POST" : "PATCH";
            q.url = google::ApiUrl("/upload/drive/v3/files") + (id.empty() ? "" : "/" + http::UrlEncode(id)) + "?uploadType=multipart&fields=id";
            q.headers = { { "Content-Type", "multipart/related; boundary=" + boundary } };
            q.body = "--" + boundary + "\r\nContent-Type: application/json; charset=UTF-8\r\n\r\n" + metadata + "\r\n--" + boundary + "\r\nContent-Type: " + mime +
                     "\r\n\r\n" + data + "\r\n--" + boundary + "--\r\n";
            q.timeoutMs = 30000;
            http::Response r = Call(q);
            json::Value v;
            if (r.status == 404)
                return {};
            if (!json::Parse(r.body, v) || v.Text("id").empty())
                Unexpected();
            return v.Text("id");
        }

        std::string FolderId(std::vector<Entry>& list, const char* kind, const char* name, const std::string& parent)
        {
            const Entry* best = nullptr;
            for (const Entry& e : list)
                if (e.kind == kind && (!best || e.created < best->created))
                    best = &e;
            if (best)
                return best->id;
            http::Request q;
            q.method = "POST";
            q.url = google::ApiUrl("/drive/v3/files?fields=id");
            q.headers = { { "Content-Type", "application/json; charset=UTF-8" } };
            q.body = Metadata(name, { { "kind", kind } }, parent, "application/vnd.google-apps.folder");
            json::Value v;
            http::Response r = Call(q);
            if (r.status == 404 || !json::Parse(r.body, v) || v.Text("id").empty())
                throw Stop{ Result::Failed, T("não foi possível criar a pasta no Google Drive", "could not create the folder in Google Drive") };
            Entry e;
            e.id = v.Text("id"), e.kind = kind;
            list.push_back(e);
            return e.id;
        }

        // ---- achievements as text ----
        std::string ListText(const achievements::Unlocked& list)
        {
            std::string s;
            for (auto& [id, time] : list)
                s += std::to_string(id) + "\t" + std::to_string(time) + "\n";
            return s;
        }

        achievements::Unlocked ParseList(const std::string& text)
        {
            achievements::Unlocked list;
            for (const char* p = text.c_str(); *p;)
            {
                char* end = nullptr;
                unsigned long id = strtoul(p, &end, 10);
                if (end != p && id && id < 65536 && *end == '\t' && list.size() < 1024)
                    list[uint32_t(id)] = std::max<int64_t>(strtoll(end + 1, nullptr, 10), 0);
                p += strcspn(p, "\n");
                if (*p)
                    p++;
            }
            return list;
        }

        // ---- one sync ----
        struct Job
        {
            const fs::path& root;
            const Choice& choice;
            Status out;
            State state;
            std::vector<Entry> list;

            void Upload(const Snapshot& s, const std::vector<std::string>& ancestors)
            {
                Package p;
                p.rev = RandomHex(4), p.hash = s.hash, p.ancestors = ancestors, p.pc = PcName(), p.time = s.time;
                p.created = int64_t(time(nullptr)) * 1000;
                Data zip;
                if (!Pack(s, p.pc, zip))
                    throw Stop{ Result::Failed, "zip" };
                Properties props = { { "kind", "save" }, { "rev", p.rev }, { "hash", p.hash }, { "pc", p.pc }, { "time", std::to_string(p.time) }, { "device", state.device } };
                for (size_t i = 0; i < ancestors.size(); i += 12) // a property holds 124 bytes
                    props.push_back({ "anc" + std::to_string(i / 12), Join({ ancestors.begin() + i, ancestors.begin() + std::min(i + 12, ancestors.size()) }) });
                std::string parent = FolderId(list, "saves", "saves", FolderId(list, "root", "Project Vestroia", ""));
                p.fileId = SendFile("", Metadata(Stamp(s.time) + "_" + FileSafe(p.pc) + "_" + p.rev + ".zip", props, parent, nullptr), zip, "application/zip");
                if (p.fileId.empty())
                    throw Stop{ Result::Failed, T("a pasta sumiu do Google Drive; sincronize de novo", "the folder is gone from Google Drive; sync again") };
                state.base = p;
                out.uploaded = true;
                SaveState(root, state);
                Log(root, "sent save " + p.rev + " (" + std::to_string(zip.size()) + " bytes)");
                Entry e;
                e.id = p.fileId, e.kind = "save", e.package = p;
                list.push_back(e);
                Prune();
            }

            // Old versions go to the Drive's trash (30 days). Not being able to is no reason to fail.
            void Prune()
            {
                std::vector<Package> all;
                for (const Entry& k : list)
                    if (k.kind == "save")
                        all.push_back(k.package);
                try
                {
                    for (const Package& old : ToPrune(all))
                    {
                        http::Request q;
                        q.method = "PATCH";
                        q.url = google::ApiUrl("/drive/v3/files/") + http::UrlEncode(old.fileId) + "?fields=id";
                        q.headers = { { "Content-Type", "application/json; charset=UTF-8" } };
                        q.body = "{\"trashed\":true}";
                        Call(q);
                        Log(root, "old save " + old.rev + " to the trash");
                    }
                }
                catch (const Stop&)
                {
                }
            }

            Snapshot Fetch(const Package& p, Data* raw = nullptr)
            {
                Data zip = Download(p.fileId, kMaxPackage);
                Snapshot s;
                std::string pc;
                bool damaged = false;
                if (!Unpack(zip, s, pc) || s.hash != p.hash || !HasSave(s.files, damaged))
                    throw Stop{ Result::Failed, T("o save que está no Google Drive está danificado", "the save in Google Drive is damaged") };
                if (!s.time)
                    s.time = p.time;
                if (raw)
                    *raw = std::move(zip);
                return s;
            }

            Snapshot TakeRemote(const Snapshot& now, const Package& p)
            {
                Snapshot next = Fetch(p);
                std::string error;
                CheckCancel();
                if (!Replace(root, now, next, error))
                    throw Stop{ g_cancel ? Result::Cancelled : Result::Failed, error };
                state.base = p;
                out.downloaded = true;
                SaveState(root, state);
                Log(root, "received save " + p.rev);
                return next;
            }

            void Save()
            {
                Snapshot now;
                std::string error;
                if (!TakeSnapshot(root, now, error))
                    throw Stop{ Result::Failed, error };
                std::vector<Package> remote;
                for (const Entry& e : list)
                    if (e.kind == "save")
                        remote.push_back(e.package);
                Decision d = Decide(now.hash, state.base, remote);
                switch (d.action)
                {
                case Action::Nothing:
                    if (now.damaged)
                        throw Stop{ Result::Failed, T("o save deste PC parece danificado; nada foi enviado", "the save on this PC looks damaged; nothing was sent") };
                    break;
                case Action::InSync: state.base = d.with; break;
                case Action::Upload: Upload(now, d.ancestors); break;
                case Action::Download: TakeRemote(now, d.with); break;
                case Action::Ask: Question(now, d, remote); break;
                }
            }

            void Question(const Snapshot& now, const Decision& d, const std::vector<Package>& remote)
            {
                std::vector<std::string> heads;
                for (const Package& h : d.heads)
                    heads.push_back(h.rev);
                bool current = choice.made && std::is_permutation(heads.begin(), heads.end(), choice.shown.begin(), choice.shown.end());
                if (current && choice.local && !now.hash.empty())
                {
                    // The other version is kept here as a copy, unless it is damaged.
                    for (const Package& h : d.heads)
                        if (h.hash != now.hash)
                            try
                            {
                                Data zip;
                                Fetch(h, &zip);
                                KeepCopy(root, zip, h.pc);
                            }
                            catch (const Stop& s)
                            {
                                if (s.result != Result::Failed)
                                    throw;
                            }
                    Log(root, "the player chose the save of this PC");
                    Upload(now, MadeFrom(d.heads, remote));
                    return;
                }
                if (current && !choice.local)
                    for (const Package& h : d.heads)
                        if (h.rev == choice.rev)
                        {
                            Log(root, "the player chose save " + h.rev);
                            Snapshot taken = TakeRemote(now, h);
                            if (d.heads.size() > 1) // joins the branches, so nobody is asked again
                                Upload(taken, MadeFrom(d.heads, remote));
                            return;
                        }
                out.why = d.why;
                if (!now.hash.empty())
                    out.versions.push_back({ true, "", PcName(), now.time });
                for (const Package& h : d.heads)
                    out.versions.push_back({ false, h.rev, h.pc, h.time });
                throw Stop{ Result::Question, {} };
            }

            // Achievements: the union of every PC's list, each with its oldest date. Never a question.
            void Achievements()
            {
                namespace va = achievements;
                const fs::path userdata = root / "userdata";
                va::Unlocked mine = va::LoadUnlocked(userdata), all = mine;
                std::string before = Sha256(ListText(mine));
                bool same = before == state.achievements; // nothing was lost here since the last sync
                std::string ownId, ownHash;
                int64_t ownCreated = 0;
                std::vector<std::string> merged;
                for (const Entry& e : list)
                {
                    if (e.kind != "achievements")
                        continue;
                    if (e.device == state.device && (ownId.empty() || e.created < ownCreated))
                        ownId = e.id, ownHash = e.hash, ownCreated = e.created;
                    merged.push_back(e.hash);
                    if (e.hash == before || (same && Contains(state.merged, e.hash)))
                        continue;
                    for (auto& [id, time] : ParseList(Download(e.id, 1u << 20)))
                    {
                        auto [it, added] = all.emplace(id, time);
                        if (!added && time && (!it->second || time < it->second))
                            it->second = time;
                    }
                }
                std::string after = Sha256(ListText(all));
                if (after != before)
                {
                    SwapLock lock;
                    if (g_cancel)
                        throw Stop{ Result::Cancelled, {} };
                    if (!lock.held || GameRunning())
                        throw Stop{ Result::GameRunning, {} };
                    if (!va::SaveUnlocked(userdata, all))
                        throw Stop{ Result::Failed, T("não foi possível gravar as conquistas neste PC", "could not write the achievements on this PC") };
                    out.achievements = int(all.size() - mine.size());
                    Log(root, "achievements: " + std::to_string(out.achievements) + " from other PCs, " + std::to_string(all.size()) + " in total");
                }
                if (!all.empty() && ownHash != after)
                {
                    const char* mime = "text/tab-separated-values";
                    std::string pc = PcName(), sent;
                    Properties props = { { "kind", "achievements" }, { "device", state.device }, { "hash", after }, { "pc", pc } };
                    if (!ownId.empty())
                        sent = SendFile(ownId, Metadata("", props, "", nullptr), ListText(all), mime);
                    if (sent.empty())
                    {
                        std::string parent = FolderId(list, "lists", "conquistas", FolderId(list, "root", "Project Vestroia", ""));
                        sent = SendFile("", Metadata(FileSafe(pc) + "_" + state.device + ".tsv", props, parent, nullptr), ListText(all), mime);
                    }
                    if (sent.empty())
                        throw Stop{ Result::Failed, T("a pasta sumiu do Google Drive; sincronize de novo", "the folder is gone from Google Drive; sync again") };
                    merged.push_back(after);
                    Log(root, "sent the achievements (" + std::to_string(all.size()) + ")");
                }
                state.achievements = after;
                state.merged = merged;
            }

            void Run()
            {
                std::error_code ec;
                if (root.empty() || !fs::exists(root / "game" / "default.xex", ec))
                    throw Stop{ Result::NoGame, {} };
                if (!google::SignedIn())
                    throw Stop{ Result::SignedOut, {} };
                if (GameRunning())
                    throw Stop{ Result::GameRunning, {} };
                Recover(root);
                state = LoadState(root);
                std::string account = Sha256(google::Account()).substr(0, 16);
                if (state.account != account) // another Drive: nothing in common with it yet
                {
                    state.base = {};
                    state.merged.clear();
                    state.account = account;
                }
                list = List();
                Achievements();
                Save();
                state.lastSync = time(nullptr);
                if (!SaveState(root, state))
                    throw Stop{ Result::Failed, T("não foi possível gravar neste PC", "could not write on this PC") };
            }
        };

        Status SyncLocked(const fs::path& root, const Choice& choice)
        {
            Job job{ root, choice };
            // One at a time per install (the window and the helper of the last game).
            std::string folder = Narrow(root.lexically_normal().generic_wstring());
            std::transform(folder.begin(), folder.end(), folder.begin(), [](unsigned char c) { return char(tolower(c)); });
            HANDLE mutex = CreateMutexW(nullptr, FALSE, Widen("Local\\ProjectVestroiaCloudSync-" + Sha256(folder).substr(0, 16)).c_str());
            bool held = false;
            for (int i = 0; i < 300 && !held && !g_cancel; i++) // the helper of the last game may be at it
            {
                DWORD w = WaitForSingleObject(mutex, 100);
                held = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
            }
            job.out.result = Result::Ok;
            if (!held)
            {
                job.out.result = g_cancel ? Result::Cancelled : Result::Failed;
                job.out.error = g_cancel ? "" : T("outra sincronização está em andamento", "another sync is running");
            }
            else
                try
                {
                    job.Run();
                }
                catch (const Stop& s)
                {
                    job.out.result = s.result;
                    job.out.error = s.error;
                    if (s.result == Result::Question)
                        SaveState(root, job.state); // the achievements were done
                }
                catch (const std::exception&) // disk errors of std::filesystem
                {
                    job.out.result = Result::Failed;
                    job.out.error = T("não foi possível gravar neste PC", "could not write on this PC");
                }
            if (held)
                ReleaseMutex(mutex);
            CloseHandle(mutex);
            if (job.out.result != Result::NoGame && job.out.result != Result::SignedOut)
            {
                static const char* names[] = { "none", "ok", "offline", "signed out", "question", "game running", "no game", "cancelled", "failed" };
                Log(root, std::string("sync: ") + names[int(job.out.result)] + (job.out.error.empty() ? "" : " - " + job.out.error));
            }
            return job.out;
        }

        bool Begin()
        {
            std::lock_guard lock(g_mutex);
            if (g_status.working)
                return false;
            g_status.working = true;
            g_cancel = false;
            return true;
        }

        Status Finish(Status s)
        {
            std::lock_guard lock(g_mutex);
            s.finished = g_status.finished + 1;
            return g_status = s;
        }
    }

    Status Sync(const fs::path& root, const Choice& choice) { return Begin() ? Finish(SyncLocked(root, choice)) : Get(); }

    void SyncAsync(const fs::path& root, const Choice& choice)
    {
        if (Begin())
            std::thread([root, choice] { Finish(SyncLocked(root, choice)); }).detach();
    }

    Status Get()
    {
        std::lock_guard lock(g_mutex);
        return g_status;
    }

    void Cancel()
    {
        g_cancel = true;
        SwapLock lock; // a replacement that already started ends first
    }

    int64_t LastSync(const fs::path& root)
    {
        Data text;
        if (ReadFile(Folder(root) / "state.txt", text, 1u << 20) != Read::Ok)
            return 0;
        size_t at = text.find("last_sync=");
        return at == std::string::npos ? 0 : strtoll(text.c_str() + at + 10, nullptr, 10);
    }

    bool Auto() { return GetPrivateProfileIntW(L"cloud", L"auto", 1, SettingsPath().c_str()) != 0; }
    void SetAuto(bool on) { WritePrivateProfileStringW(L"cloud", L"auto", on ? L"1" : L"0", SettingsPath().c_str()); }

    std::vector<Backup> Backups(const fs::path& root)
    {
        std::vector<Backup> list;
        std::error_code ec;
        for (auto& e : fs::directory_iterator(BackupFolder(root), ec))
            if (e.path().extension() == ".zip")
            {
                Backup b;
                b.file = e.path();
                b.saved = TimeOf(e.path());
                Data zip;
                Snapshot s;
                if (ReadFile(e.path(), zip, kMaxPackage) == Read::Ok && Unpack(zip, s, b.pc))
                    b.time = s.time, b.hash = s.hash;
                list.push_back(b);
            }
        std::sort(list.begin(), list.end(), [](const Backup& a, const Backup& b) { return a.saved != b.saved ? a.saved > b.saved : a.file > b.file; });
        return list;
    }

    bool Restore(const fs::path& root, const fs::path& file, std::string& error)
    {
        if (!Begin())
        {
            error = T("espere a sincronização terminar", "wait for the sync to finish");
            return false;
        }
        Snapshot now, next;
        Data zip;
        std::string pc;
        bool damaged = false, ok = false;
        if (ReadFile(file, zip, kMaxPackage) != Read::Ok || !Unpack(zip, next, pc) || !HasSave(next.files, damaged))
            error = T("essa cópia está danificada", "that copy is damaged");
        else if (TakeSnapshot(root, now, error))
        {
            ok = now.hash == next.hash || Replace(root, now, next, error);
            if (ok)
                Log(root, "a copy was restored");
        }
        std::lock_guard lock(g_mutex);
        g_status.working = false;
        return ok;
    }

    SwapLock::SwapLock()
    {
        m_mutex = CreateMutexW(nullptr, FALSE, L"Local\\ProjectVestroiaCloudSwap");
        DWORD w = m_mutex ? WaitForSingleObject(m_mutex, 10000) : WAIT_FAILED;
        held = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
    }

    SwapLock::~SwapLock()
    {
        if (held)
            ReleaseMutex(m_mutex);
        if (m_mutex)
            CloseHandle(m_mutex);
    }

    void StartHelper(const fs::path& root, unsigned long gamePid)
    {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring folder = root.wstring();
        if (!folder.empty() && folder.back() == L'\\')
            folder += L'.'; // "C:\" would escape the closing quote
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --cloud-after-game " + std::to_wstring(gamePid) + L" \"" + folder + L"\"";
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }

    bool CommandLine(int argc, wchar_t** argv, int& code)
    {
        const std::wstring what = argc > 1 ? argv[1] : L"";
        if (what == L"--cloud-after-game" && argc >= 4)
        {
            if (HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, wcstoul(argv[2], nullptr, 10)))
            {
                WaitForSingleObject(game, INFINITE);
                CloseHandle(game);
            }
            for (int i = 0; i < 4; i++) // no internet right now: a few more tries, then the next start of the launcher
            {
                Sleep(i ? 30000 : 500);
                if (Sync(argv[3]).result != Result::Offline)
                    break;
            }
            return true;
        }
        if (what == L"--cloud-sync" && argc >= 4)
        {
            Status s = Sync(argv[2]);
            if (argc >= 5 && s.result == Result::Question)
            {
                Choice choice;
                choice.made = true;
                choice.local = std::wstring(argv[4]) == L"local";
                choice.rev = std::wstring(argv[4]) == L"remote" && !s.versions.empty() ? s.versions.back().rev : Narrow(argv[4]);
                for (const Version& v : s.versions)
                    if (!v.local)
                        choice.shown.push_back(v.rev);
                s = Sync(argv[2], choice);
            }
            if (FILE* f = _wfopen(argv[3], L"wb"))
            {
                fprintf(f, "result=%d\nwhy=%d\ndownloaded=%d\nuploaded=%d\nachievements=%d\nerror=%s\n", int(s.result), int(s.why), s.downloaded, s.uploaded, s.achievements,
                        s.error.c_str());
                for (const Version& v : s.versions)
                    fprintf(f, "version=%s,%s,%lld\n", v.local ? "local" : v.rev.c_str(), v.pc.c_str(), static_cast<long long>(v.time));
                fclose(f);
            }
            code = int(s.result);
            return true;
        }
        if (google::Testing() && what == L"--cloud-login" && argc >= 3) // <out.txt>
        {
            google::LoginAsync();
            google::Login login;
            std::string error;
            while ((login = google::LoginState(&error)) == google::Login::Waiting)
                Sleep(20);
            if (FILE* f = _wfopen(argv[2], L"wb"))
            {
                fprintf(f, "login=%d\nerror=%s\naccount=%s\n", int(login), error.c_str(), google::Account().c_str());
                fclose(f);
            }
            code = int(login);
            return true;
        }
        return false;
    }
}
