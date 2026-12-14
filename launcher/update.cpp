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
        std::mutex g_mutex;
        Status g_status;
        std::atomic<bool> g_running{ false };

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

        // Newest commit of main through the public GitHub API (works once the repository is public).
        std::string ApiLatest()
        {
            std::string repo = kRepoUrl;
            const std::string prefix = "https://github.com/";
            if (repo.rfind(prefix, 0) != 0)
                return {};
            std::wstring path = L"/repos/" + Widen(repo.substr(prefix.size())) + L"/commits/main";
            std::string body;
            HINTERNET session = WinHttpOpen(L"ProjectVestroia-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                            WINHTTP_NO_PROXY_BYPASS, 0);
            if (!session)
                return {};
            WinHttpSetTimeouts(session, 10000, 10000, 10000, 10000);
            HINTERNET connect = WinHttpConnect(session, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
            HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                        : nullptr;
            const wchar_t* headers = L"Accept: application/vnd.github.sha\r\n";
            DWORD status = 0, size = sizeof(status);
            if (request && WinHttpSendRequest(request, headers, DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(request, nullptr) &&
                WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                                    WINHTTP_NO_HEADER_INDEX) &&
                status == 200)
            {
                char buf[256];
                DWORD n = 0;
                while (body.size() < 4096 && WinHttpReadData(request, buf, sizeof(buf), &n) && n)
                    body.append(buf, n);
            }
            if (request)
                WinHttpCloseHandle(request);
            if (connect)
                WinHttpCloseHandle(connect);
            WinHttpCloseHandle(session);
            body = Trim(body);
            return IsHash(body) ? body : std::string();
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
                // Package: the newest commit through git (if installed and allowed), else the public API.
                std::string remote;
                if (RunGit({}, L"ls-remote " + Widen(kRepoUrl) + L".git refs/heads/main", out, 30000) == 0 && out.size() >= 40)
                    remote = out.substr(0, 40);
                if (!IsHash(remote))
                    remote = ApiLatest();
                if (!IsHash(remote))
                    s.error = out.empty() ? "GitHub not reachable" : LastLine(out);
                else if (!IsHash(built))
                    s.error = "unknown build";
                else
                {
                    s.remote = remote.substr(0, 7);
                    s.state = remote == built ? State::UpToDate : State::Available;
                }
            }
            s.finishedAt = GetTickCount64();
            std::lock_guard lock(g_mutex);
            g_status = s;
        }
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
