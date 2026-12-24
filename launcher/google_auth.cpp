// See google_auth.h.
#include "google_auth.h"
#include "google_client.h" // generated: launcher.cmake
#include "http.h"
#include "vestroia.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <dpapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace vestroia::google
{
    namespace
    {
        constexpr const char* kScope = "https://www.googleapis.com/auth/drive.file";
        constexpr uint64_t kLoginMs = 3 * 60 * 1000;

        std::string TestBase()
        {
            static const std::string base = [] {
                const char* v = getenv("VESTROIA_CLOUD_TEST");
                std::string s = v ? v : "";
                return s.rfind("http://127.0.0.1:", 0) == 0 ? s : std::string();
            }();
            return base;
        }

        std::string ClientId() { return TestBase().empty() ? VESTROIA_GOOGLE_ID : "test-client"; }
        std::string ClientSecret() { return TestBase().empty() ? VESTROIA_GOOGLE_SECRET : "test-secret"; }
        std::string AuthUrl() { return TestBase().empty() ? "https://accounts.google.com/o/oauth2/v2/auth" : TestBase() + "/auth"; }
        std::string TokenUrl() { return TestBase().empty() ? "https://oauth2.googleapis.com/token" : TestBase() + "/token"; }

        struct Saved
        {
            std::string refresh, email;
        };
        std::mutex g_mutex; // guards what follows
        bool g_loaded = false;
        Saved g_saved;
        std::string g_access;
        uint64_t g_accessUntil = 0;

        std::atomic<int> g_login{ int(Login::Idle) };
        std::atomic<bool> g_cancel{ false };
        std::string g_loginError; // g_mutex

        fs::path TokenFile()
        {
            if (!TestBase().empty())
            {
                wchar_t dir[MAX_PATH] = {};
                GetEnvironmentVariableW(L"VESTROIA_CLOUD_TEST_DIR", dir, MAX_PATH);
                return fs::path(dir) / "google.dat";
            }
            // Started by RecompLauncher: everything stays in the game's own data folder, which it moves and backs up.
            wchar_t data[MAX_PATH] = {};
            if (DWORD n = GetEnvironmentVariableW(L"RECOMPLAUNCHER_DATA", data, MAX_PATH); n && n < MAX_PATH)
                return fs::path(data) / "google.dat";
            PWSTR path = nullptr;
            fs::path result;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path)))
                result = fs::path(path) / "ProjectVestroia" / "google.dat";
            CoTaskMemFree(path);
            return result;
        }

        bool Crypt(const std::string& in, std::string& out, bool protect)
        {
            DATA_BLOB a = { DWORD(in.size()), reinterpret_cast<BYTE*>(const_cast<char*>(in.data())) }, b = {};
            BOOL ok = protect ? CryptProtectData(&a, L"Project Vestroia", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &b)
                              : CryptUnprotectData(&a, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &b);
            if (!ok)
                return false;
            out.assign(reinterpret_cast<char*>(b.pbData), b.cbData);
            SecureZeroMemory(b.pbData, b.cbData);
            LocalFree(b.pbData);
            return true;
        }

        void Load() // g_mutex held
        {
            if (g_loaded)
                return;
            g_loaded = true;
            g_saved = {};
            FILE* f = _wfopen(TokenFile().c_str(), L"rb");
            if (!f)
                return;
            std::string data, plain;
            char buffer[4096];
            while (size_t n = fread(buffer, 1, sizeof(buffer), f))
                data.append(buffer, n);
            fclose(f);
            json::Value v;
            if (data.size() < 65536 && Crypt(data, plain, false) && json::Parse(plain, v))
                g_saved = { v.Text("refresh"), v.Text("email") };
        }

        bool Store() // g_mutex held
        {
            std::string data;
            if (!Crypt("{\"refresh\":" + json::Quote(g_saved.refresh) + ",\"email\":" + json::Quote(g_saved.email) + "}", data, true))
                return false;
            fs::path path = TokenFile(), temp = path;
            temp += L".tmp";
            std::error_code ec;
            fs::create_directories(path.parent_path(), ec);
            FILE* f = _wfopen(temp.c_str(), L"wb");
            if (!f)
                return false;
            bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
            ok = fclose(f) == 0 && ok;
            return ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        }

        void Forget() // g_mutex held
        {
            g_saved = {};
            g_access.clear();
            g_loaded = true;
            std::error_code ec;
            fs::remove(TokenFile(), ec);
        }

        std::string Base64Url(const uint8_t* p, size_t n)
        {
            static const char* abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
            std::string s;
            for (size_t i = 0; i < n; i += 3)
            {
                uint32_t v = p[i] << 16 | (i + 1 < n ? p[i + 1] : 0) << 8 | (i + 2 < n ? p[i + 2] : 0);
                s += abc[v >> 18 & 63];
                s += abc[v >> 12 & 63];
                if (i + 1 < n)
                    s += abc[v >> 6 & 63];
                if (i + 2 < n)
                    s += abc[v & 63];
            }
            return s;
        }

        std::string RandomText()
        {
            uint8_t bytes[48] = {};
            if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
                return {};
            return Base64Url(bytes, sizeof(bytes));
        }

        std::string Challenge(const std::string& verifier)
        {
            uint8_t digest[32] = {};
            BCRYPT_ALG_HANDLE alg = nullptr;
            if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
                return {};
            NTSTATUS s = BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(verifier.data())), ULONG(verifier.size()), digest, sizeof(digest));
            BCryptCloseAlgorithmProvider(alg, 0);
            return s == 0 ? Base64Url(digest, sizeof(digest)) : std::string();
        }

        http::Response PostForm(const std::string& url, const std::vector<std::pair<std::string, std::string>>& fields)
        {
            http::Request q;
            q.method = "POST";
            q.url = url;
            q.headers = { { "Content-Type", "application/x-www-form-urlencoded" } };
            for (auto& [name, value] : fields)
                q.body += (q.body.empty() ? "" : "&") + name + "=" + http::UrlEncode(value);
            return http::Send(q);
        }

        std::string Decode(const std::string& s) // percent-encoding of a query
        {
            std::string out;
            for (size_t i = 0; i < s.size(); i++)
                if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2]))
                    out += char(strtoul(s.substr(i + 1, 2).c_str(), nullptr, 16)), i += 2;
                else
                    out += s[i] == '+' ? ' ' : s[i];
            return out;
        }

        std::string QueryValue(const std::string& query, const std::string& name)
        {
            for (size_t at = 0; at < query.size();)
            {
                size_t end = std::min(query.find('&', at), query.size());
                if (query.compare(at, name.size() + 1, name + "=") == 0)
                    return Decode(query.substr(at + name.size() + 1, end - at - name.size() - 1));
                at = end + 1;
            }
            return {};
        }

        void Answer(SOCKET s, const char* status, const std::string& text)
        {
            std::string html = "<!doctype html><meta charset=\"utf-8\"><title>Project Vestroia</title><body style=\"font:18px 'Segoe UI',sans-serif;background:#1a191f;"
                               "color:#f2f1f5;display:grid;place-items:center;height:90vh\"><div><b style=\"color:#ff7d7d\">PROJECT VESTROIA</b><p>" + text + "</p></div>";
            std::string all = std::string("HTTP/1.1 ") + status + "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " + std::to_string(html.size()) +
                              "\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n" + html;
            send(s, all.data(), int(all.size()), 0);
            shutdown(s, SD_SEND);
        }

        // Waits for the browser to come back with ?code=...&state=... Anything else (favicon, another program) is ignored.
        bool WaitForCode(SOCKET server, const std::string& state, std::string& code, std::string& error)
        {
            uint64_t end = GetTickCount64() + kLoginMs;
            while (!g_cancel)
            {
                if (GetTickCount64() > end)
                {
                    error = T("o tempo para entrar acabou", "the time to sign in ran out");
                    return false;
                }
                fd_set set;
                FD_ZERO(&set);
                FD_SET(server, &set);
                timeval wait = { 0, 200000 };
                if (select(0, &set, nullptr, nullptr, &wait) <= 0)
                    continue;
                SOCKET s = accept(server, nullptr, nullptr);
                if (s == INVALID_SOCKET)
                    continue;
                DWORD timeout = 3000;
                setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout));
                std::string request;
                char buffer[2048];
                while (request.size() < 16384 && request.find("\r\n\r\n") == std::string::npos)
                {
                    int n = recv(s, buffer, sizeof(buffer), 0);
                    if (n <= 0)
                        break;
                    request.append(buffer, size_t(n));
                }
                std::string path = request.rfind("GET ", 0) == 0 ? request.substr(4, request.find(' ', 4) - 4) : std::string();
                size_t mark = path.find('?');
                std::string query = mark == std::string::npos ? std::string() : path.substr(mark + 1);
                bool done = false;
                if (path.rfind("/?", 0) != 0 || QueryValue(query, "state") != state)
                    Answer(s, "404 Not Found", "404");
                else if (std::string refused = QueryValue(query, "error"); !refused.empty())
                {
                    Answer(s, "200 OK", T("O login não foi autorizado. Você pode fechar esta aba.", "The sign-in was not allowed. You can close this tab."));
                    error = refused == "access_denied" ? T("a permissão não foi dada", "the permission was not given") : refused;
                    done = true;
                }
                else if (code = QueryValue(query, "code"); !code.empty())
                {
                    Answer(s, "200 OK", T("Pronto! Você já pode fechar esta aba e voltar ao launcher.", "Done! You can close this tab and go back to the launcher."));
                    done = true;
                }
                else
                    Answer(s, "404 Not Found", "404");
                closesocket(s);
                if (done)
                    return !code.empty();
            }
            return false;
        }

        // Description of a failed answer of Google, without anything secret.
        std::string Explain(const http::Response& r)
        {
            if (!r.status)
                return T("sem conexão com o Google", "no connection to Google");
            json::Value v;
            std::string what;
            if (json::Parse(r.body, v))
                what = v["error"].type == json::Value::Type::String ? v.Text("error") : v["error"].Text("message");
            return "HTTP " + std::to_string(r.status) + (what.empty() ? "" : " (" + what.substr(0, 160) + ")");
        }

        void RunLogin()
        {
            std::string error, code, verifier = RandomText(), state = RandomText(), challenge = Challenge(verifier);
            auto finish = [&](Login result) {
                {
                    std::lock_guard lock(g_mutex);
                    g_loginError = error;
                }
                g_login = int(g_cancel ? Login::Cancelled : result);
            };
            WSADATA wsa;
            if (verifier.empty() || state.empty() || challenge.empty() || WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
            {
                error = "init";
                return finish(Login::Failed);
            }
            SOCKET server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in address = {};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            int size = sizeof(address);
            if (server == INVALID_SOCKET || bind(server, reinterpret_cast<sockaddr*>(&address), size) != 0 || listen(server, 8) != 0 ||
                getsockname(server, reinterpret_cast<sockaddr*>(&address), &size) != 0)
            {
                error = T("não foi possível esperar a resposta do navegador", "could not wait for the browser's answer");
                if (server != INVALID_SOCKET)
                    closesocket(server);
                WSACleanup();
                return finish(Login::Failed);
            }
            std::string redirect = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/";
            std::string url = AuthUrl() + "?response_type=code&access_type=offline&prompt=consent%20select_account&code_challenge_method=S256&client_id=" +
                              http::UrlEncode(ClientId()) + "&redirect_uri=" + http::UrlEncode(redirect) + "&scope=" + http::UrlEncode(kScope) +
                              "&code_challenge=" + challenge + "&state=" + state + "&hl=" + T("pt-BR", "en");
            bool opened;
            if (!TestBase().empty())
            {
                FILE* f = _wfopen((TokenFile().parent_path() / "browser.txt").c_str(), L"wb");
                opened = f && fputs(url.c_str(), f) >= 0;
                if (f)
                    fclose(f);
            }
            else
                opened = INT_PTR(ShellExecuteW(nullptr, L"open", Widen(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
            bool ok = opened && WaitForCode(server, state, code, error);
            if (!opened)
                error = T("não foi possível abrir o navegador", "could not open the browser");
            closesocket(server);
            WSACleanup();
            if (!ok)
                return finish(Login::Failed);

            http::Response r = PostForm(TokenUrl(), { { "grant_type", "authorization_code" }, { "code", code }, { "client_id", ClientId() },
                                                      { "client_secret", ClientSecret() }, { "redirect_uri", redirect }, { "code_verifier", verifier } });
            json::Value v;
            if (r.status != 200 || !json::Parse(r.body, v) || v.Text("access_token").empty() || v.Text("refresh_token").empty())
            {
                error = r.status == 200 ? std::string(T("resposta inesperada do Google", "unexpected answer from Google")) : Explain(r);
                return finish(Login::Failed);
            }
            // The player can untick the permission on Google's page.
            if (v.Text("scope").find(kScope) == std::string::npos)
            {
                error = T("marque a permissão do Google Drive na tela do Google", "tick the Google Drive permission on Google's page");
                return finish(Login::Failed);
            }
            http::Request who;
            who.url = ApiUrl("/drive/v3/about?fields=user(emailAddress)");
            who.headers = { { "Authorization", "Bearer " + v.Text("access_token") } };
            http::Response about = http::Send(who);
            json::Value a;
            json::Parse(about.body, a);
            if (about.status != 200)
            {
                error = Explain(about);
                return finish(Login::Failed);
            }
            if (g_cancel)
                return finish(Login::Cancelled);
            {
                std::lock_guard lock(g_mutex);
                g_loaded = true;
                g_saved = { v.Text("refresh_token"), a["user"].Text("emailAddress") };
                g_access = v.Text("access_token");
                g_accessUntil = GetTickCount64() + uint64_t(std::max(v["expires_in"].number - 60, 0.0) * 1000);
                if (!Store())
                {
                    Forget();
                    error = T("não foi possível guardar o login", "could not keep the sign-in");
                }
            }
            finish(error.empty() ? Login::Done : Login::Failed);
        }
    }

    bool Testing() { return !TestBase().empty(); }
    bool Available() { return !ClientId().empty(); }

    bool SignedIn()
    {
        std::lock_guard lock(g_mutex);
        Load();
        return Available() && !g_saved.refresh.empty();
    }

    std::string Account()
    {
        std::lock_guard lock(g_mutex);
        Load();
        return g_saved.email;
    }

    void LoginAsync()
    {
        if (!Available() || g_login.exchange(int(Login::Waiting)) == int(Login::Waiting))
            return;
        g_cancel = false;
        std::thread(RunLogin).detach();
    }

    void CancelLogin() { g_cancel = true; }
    Login LoginNow() { return Login(g_login.load()); }

    Login LoginState(std::string* error)
    {
        Login now = Login(g_login.load());
        if (now == Login::Idle || now == Login::Waiting)
            return now;
        g_login = int(Login::Idle);
        std::lock_guard lock(g_mutex);
        if (error)
            *error = g_loginError;
        return now;
    }

    void SignOut()
    {
        std::lock_guard lock(g_mutex);
        Forget();
    }

    Token AccessToken(std::string& token, bool renew, std::string& error)
    {
        static std::mutex renewing; // the network is used without g_mutex: the window reads SignedIn() every frame
        std::lock_guard one(renewing);
        std::string refresh;
        {
            std::lock_guard lock(g_mutex);
            Load();
            refresh = g_saved.refresh;
            if (refresh.empty())
                return Token::SignedOut;
            if (!renew && !g_access.empty() && GetTickCount64() < g_accessUntil)
            {
                token = g_access;
                return Token::Ok;
            }
        }
        http::Response r;
        for (int attempt = 0; attempt < 3; attempt++)
        {
            r = PostForm(TokenUrl(), { { "grant_type", "refresh_token" }, { "refresh_token", refresh }, { "client_id", ClientId() },
                                       { "client_secret", ClientSecret() } });
            if (r.status && r.status < 500 && r.status != 429)
                break;
            if (attempt < 2)
                Sleep(500u << attempt);
        }
        if (!r.status)
            return Token::Offline;
        json::Value v;
        bool parsed = json::Parse(r.body, v);
        std::lock_guard lock(g_mutex);
        if (g_saved.refresh != refresh)
            return Token::SignedOut; // the player signed out (or changed the account) meanwhile
        if (r.status == 200 && parsed && !v.Text("access_token").empty())
        {
            g_access = token = v.Text("access_token");
            g_accessUntil = GetTickCount64() + uint64_t(std::max(v["expires_in"].number - 60, 0.0) * 1000);
            return Token::Ok;
        }
        if (parsed && v.Text("error") == "invalid_grant") // permission taken back, or not used for months
        {
            Forget();
            return Token::SignedOut;
        }
        error = Explain(r);
        return Token::Failed;
    }

    std::string ApiUrl(const std::string& path) { return (TestBase().empty() ? "https://www.googleapis.com" : TestBase()) + path; }
    const char* PermissionsUrl() { return "https://myaccount.google.com/connections"; }
}
