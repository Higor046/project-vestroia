// Update check (see update.h).
#include "update.h"
#include "vestroia.h"

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

namespace vestroia::update
{
    namespace
    {
        constexpr const wchar_t* kReleaseTag = L"launcher-latest"; // .github/workflows/launcher.yml
        std::mutex g_mutex;
        Status g_status;
        std::atomic<bool> g_running{ false };
        std::string g_installing; // short commit being installed (package self-update)

        bool IsHash(const std::string& s)
        {
            if (s.size() != 40)
                return false;
            for (char c : s)
                if (!isxdigit(static_cast<unsigned char>(c)))
                    return false;
            return true;
        }

        std::string Trim(const std::string& s)
        {
            size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
            return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
        }

        std::vector<std::string> Lines(const std::string& s)
        {
            std::vector<std::string> lines;
            size_t start = 0;
            while (start < s.size())
            {
                size_t end = s.find('\n', start);
                if (end == std::string::npos)
                    end = s.size();
                std::string line = Trim(s.substr(start, end - start));
                if (!line.empty())
                    lines.push_back(line);
                start = end + 1;
            }
            return lines;
        }

        std::string LastLine(const std::string& s)
        {
            std::vector<std::string> lines = Lines(s);
            return lines.empty() ? std::string("git failed") : lines.back();
        }

        fs::path GitExe()
        {
            wchar_t buf[MAX_PATH];
            if (SearchPathW(nullptr, L"git.exe", nullptr, MAX_PATH, buf, nullptr))
                return buf;
            std::error_code ec;
            wchar_t base[MAX_PATH];
            if (GetEnvironmentVariableW(L"ProgramFiles", base, MAX_PATH) && fs::exists(fs::path(base) / L"Git\\cmd\\git.exe", ec))
                return fs::path(base) / L"Git\\cmd\\git.exe";
            if (GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH) && fs::exists(fs::path(base) / L"Programs\\Git\\cmd\\git.exe", ec))
                return fs::path(base) / L"Programs\\Git\\cmd\\git.exe";
            return {};
        }

        // Runs git with no window and no prompts; stdout + stderr go to `out`. After `timeoutMs` git and
        // its helpers (git-remote-https, the credential manager) are killed together through a job.
        int RunGit(const fs::path& cwd, const std::wstring& args, std::string& out, DWORD timeoutMs)
        {
            out.clear();
            fs::path git = GitExe();
            if (git.empty())
            {
                out = "git not found";
                return -1;
            }
            SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
            HANDLE readPipe = nullptr, writePipe = nullptr;
            if (!CreatePipe(&readPipe, &writePipe, &sa, 0))
                return -1;
            SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
            HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
            STARTUPINFOW si = { sizeof(si) };
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdInput = nul;
            si.hStdOutput = writePipe;
            si.hStdError = writePipe;
            HANDLE job = CreateJobObjectW(nullptr, nullptr);
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = {};
            limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
            std::wstring cmd = L"\"" + git.wstring() + L"\" -c credential.interactive=false " + args;
            PROCESS_INFORMATION pi = {};
            BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                                     cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
            CloseHandle(writePipe);
            if (nul != INVALID_HANDLE_VALUE)
                CloseHandle(nul);
            if (!ok)
            {
                CloseHandle(readPipe);
                CloseHandle(job);
                out = "could not start git";
                return -1;
            }
            AssignProcessToJobObject(job, pi.hProcess);
            ResumeThread(pi.hThread);
            CloseHandle(pi.hThread);
            std::thread watchdog([&] {
                if (WaitForSingleObject(pi.hProcess, timeoutMs) == WAIT_TIMEOUT)
                    TerminateJobObject(job, 1);
            });
            char buf[4096];
            DWORD n = 0;
            while (ReadFile(readPipe, buf, sizeof(buf), &n, nullptr) && n)
                out.append(buf, n);
            watchdog.join();
            DWORD code = 1;
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess);
            CloseHandle(readPipe);
            CloseHandle(job); // kills any helper still running
            return int(code);
        }

        // HTTPS GET (redirects followed: GitHub release downloads go to another host). Returns the HTTP
        // status (0 = no connection); stops reading after maxBytes.
        DWORD HttpsGet(const std::wstring& host, const std::wstring& path, std::string& body, size_t maxBytes, DWORD timeoutMs = 15000)
        {
            body.clear();
            DWORD status = 0, size = sizeof(status);
            HINTERNET session = WinHttpOpen(L"ProjectVestroia-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                            WINHTTP_NO_PROXY_BYPASS, 0);
            if (!session)
                return 0;
            WinHttpSetTimeouts(session, int(timeoutMs), int(timeoutMs), int(timeoutMs), int(timeoutMs));
            HINTERNET connect = WinHttpConnect(session, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
            HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                        : nullptr;
            if (request && WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(request, nullptr) &&
                WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                                    WINHTTP_NO_HEADER_INDEX) &&
                status == 200)
            {
                std::vector<char> buf(64 * 1024);
                DWORD n = 0;
                while (body.size() < maxBytes && WinHttpReadData(request, buf.data(), DWORD(buf.size()), &n) && n)
                    body.append(buf.data(), n);
            }
            if (request)
                WinHttpCloseHandle(request);
            if (connect)
                WinHttpCloseHandle(connect);
            WinHttpCloseHandle(session);
            return status;
        }

        std::wstring RepoPath() // "/Higor046/project-vestroia"
        {
            std::string repo = kRepoUrl;
            const std::string prefix = "https://github.com";
            return repo.rfind(prefix, 0) == 0 ? Widen(repo.substr(prefix.size())) : std::wstring();
        }

        // version.txt of the rolling launcher release: "commit <40 hex>" and "sha256 <64 hex>" lines.
        bool ReleaseVersion(std::string& commit, std::string& sha256, std::string& error)
        {
            std::string body;
            DWORD status = HttpsGet(L"github.com", RepoPath() + L"/releases/download/" + kReleaseTag + L"/version.txt", body, 4096);
            if (status != 200)
            {
                error = status ? "version.txt: HTTP " + std::to_string(status) : std::string("GitHub not reachable");
                return false;
            }
            for (const std::string& line : Lines(body))
            {
                if (line.rfind("commit ", 0) == 0)
                    commit = Trim(line.substr(7));
                else if (line.rfind("sha256 ", 0) == 0)
                    sha256 = Trim(line.substr(7));
            }
            for (char& c : sha256)
                c = char(toupper(static_cast<unsigned char>(c)));
            if (!IsHash(commit) || sha256.size() != 64)
            {
                error = "version.txt: unexpected content";
                return false;
            }
            return true;
        }

        fs::path SelfPath()
        {
            wchar_t exe[MAX_PATH];
            DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
            return fs::path(std::wstring(exe, n));
        }

        void SetFailed(const std::string& error)
        {
            std::lock_guard lock(g_mutex);
            g_status.state = State::Failed;
            g_status.error = error;
            g_status.finishedAt = GetTickCount64();
        }

        void RunInstall(std::string expectedSha)
        {
            std::string body;
            DWORD status = HttpsGet(L"github.com", RepoPath() + L"/releases/download/" + kReleaseTag + L"/ProjectVestroia.exe", body,
                                    64u << 20, 60000);
            if (status != 200)
                return SetFailed(status ? "download: HTTP " + std::to_string(status) : std::string("download failed"));
            if (body.size() < (1u << 20) || body.compare(0, 2, "MZ") != 0)
                return SetFailed("download: not an executable");
            fs::path self = SelfPath();
            fs::path fresh = self;
            fresh += L".new";
            fs::path old = self;
            old += L".old";
            {
                FILE* f = _wfopen(fresh.c_str(), L"wb");
                if (!f)
                    return SetFailed("cannot write next to the launcher (folder is read-only?)");
                bool ok = fwrite(body.data(), 1, body.size(), f) == body.size();
                ok = fclose(f) == 0 && ok;
                if (!ok)
                    return SetFailed("cannot write next to the launcher (disk full?)");
            }
            if (Sha256File(fresh) != expectedSha)
            {
                DeleteFileW(fresh.c_str());
                return SetFailed("download: SHA-256 does not match version.txt");
            }
            // A running exe can be renamed (not overwritten): move it aside, put the new one in its place.
            DeleteFileW(old.c_str());
            if (!MoveFileExW(self.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                DeleteFileW(fresh.c_str());
                return SetFailed("cannot replace ProjectVestroia.exe");
            }
            if (!MoveFileExW(fresh.c_str(), self.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                MoveFileExW(old.c_str(), self.c_str(), MOVEFILE_REPLACE_EXISTING);
                DeleteFileW(fresh.c_str());
                return SetFailed("cannot replace ProjectVestroia.exe");
            }
            std::lock_guard lock(g_mutex);
            g_status.state = State::Installed;
            g_status.finishedAt = GetTickCount64();
        }

        void RunCheck()
        {
            Status s;
            s.state = State::Failed;
            std::string built = BuildCommit();
            // Testing the update flow: pretend this build is an older commit.
            if (char test[64]; GetEnvironmentVariableA("VESTROIA_UPDATE_TEST_COMMIT", test, sizeof(test)))
                built = test;
            fs::path repo = RepoRoot();
            std::string out;
            if (!repo.empty())
            {
                // Source checkout: fetch, then count what this build is missing.
                if (RunGit(repo, L"fetch --quiet --no-tags origin main", out, 60000) != 0)
                    s.error = LastLine(out);
                else if (RunGit(repo, L"rev-parse origin/main", out, 10000) != 0 || !IsHash(Trim(out)))
                    s.error = LastLine(out);
                else
                {
                    std::string remote = Trim(out);
                    s.remote = remote.substr(0, 7);
                    std::string base = built;
                    if (!IsHash(base) && RunGit(repo, L"rev-parse HEAD", out, 10000) == 0)
                        base = Trim(out);
                    if (base == remote)
                        s.state = State::UpToDate;
                    else
                    {
                        std::wstring range = Widen(base) + L"..origin/main";
                        if (RunGit(repo, L"rev-list --count " + range, out, 10000) == 0)
                            s.behind = atoi(Trim(out).c_str());
                        if (s.behind == 0) // this build already has everything (local commits not pushed yet)
                            s.state = State::UpToDate;
                        else
                        {
                            if (RunGit(repo, L"log --no-merges -n 8 --format=%s " + range, out, 10000) == 0)
                                s.changes = Lines(out);
                            s.state = State::Available;
                        }
                    }
                }
            }
            else
            {
                // Package: the launcher built for the newest commit (rolling release, see update.h).
                std::string remote, sha;
                if (!ReleaseVersion(remote, sha, s.error))
                    ;
                else if (!IsHash(built))
                    s.error = "unknown build";
                else
                {
                    s.remote = remote.substr(0, 7);
                    s.sha256 = sha;
                    s.state = remote == built ? State::UpToDate : State::Available;
                }
            }
            s.finishedAt = GetTickCount64();
            std::lock_guard lock(g_mutex);
            g_status = s;
        }
    }

    int Git(const fs::path& cwd, const std::wstring& args, std::string& out, unsigned long timeoutMs)
    {
        return RunGit(cwd, args, out, timeoutMs);
    }

    std::vector<std::string> SplitLines(const std::string& s)
    {
        return Lines(s);
    }

    fs::path RepoRoot()
    {
        fs::path dir = ExeDir();
        if (dir.filename().wstring().rfind(L"build", 0) != 0)
            return {};
        fs::path repo = dir.parent_path();
        std::error_code ec;
        if (fs::exists(repo / ".git", ec) && fs::exists(repo / "launcher" / "main.cpp", ec) && fs::exists(repo / "tools" / "scripts" / "update.ps1", ec))
            return repo;
        return {};
    }

    void InstallAsync()
    {
        std::string sha;
        {
            std::lock_guard lock(g_mutex);
            if (g_status.state != State::Available || g_status.sha256.empty())
                return;
            g_installing = g_status.remote;
            if (g_running.exchange(true))
                return;
            g_status.state = State::Installing;
            sha = g_status.sha256;
        }
        std::thread([sha] {
            RunInstall(sha);
            g_running = false;
        }).detach();
    }

    bool Restart()
    {
        std::wstring cmd = L"\"" + SelfPath().wstring() + L"\" --wait-pid " + std::to_wstring(GetCurrentProcessId()) + L" --updated-to " +
                           Widen(g_installing.empty() ? std::string("-") : g_installing);
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, ExeDir().c_str(), &si, &pi))
            return false;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }

    std::string Startup(int argc, wchar_t** argv)
    {
        std::string updatedTo;
        for (int i = 1; i + 1 < argc; i++)
        {
            std::wstring arg = argv[i];
            if (arg == L"--wait-pid")
            {
                if (HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, DWORD(_wtoi(argv[i + 1]))))
                {
                    WaitForSingleObject(p, 15000);
                    CloseHandle(p);
                }
            }
            else if (arg == L"--updated-to")
                for (wchar_t c : std::wstring(argv[i + 1]))
                    updatedTo += char(c);
        }
        fs::path old = SelfPath();
        old += L".old";
        DeleteFileW(old.c_str());
        return updatedTo;
    }

    void CheckAsync()
    {
        if (g_running.exchange(true))
            return;
        // Never a password prompt or a credential window from a background check.
        SetEnvironmentVariableW(L"GIT_TERMINAL_PROMPT", L"0");
        SetEnvironmentVariableW(L"GCM_INTERACTIVE", L"never");
        {
            std::lock_guard lock(g_mutex);
            g_status.state = State::Checking;
        }
        std::thread([] {
            RunCheck();
            g_running = false;
        }).detach();
    }

    Status Get()
    {
        std::lock_guard lock(g_mutex);
        return g_status;
    }

    bool StartUpdate(std::string& error)
    {
        fs::path repo = RepoRoot();
        if (repo.empty())
        {
            error = "not a source checkout";
            return false;
        }
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        fs::path script = repo / "tools" / "scripts" / "update.ps1";
        std::wstring cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + script.wstring() + L"\" -WaitPid " +
                           std::to_wstring(GetCurrentProcessId()) + L" -Launcher \"" + exe + L"\"";
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, repo.c_str(), &si, &pi))
        {
            error = "could not start PowerShell";
            return false;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
}
