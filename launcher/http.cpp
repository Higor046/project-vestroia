// See http.h.
#include "http.h"
#include "vestroia.h"

#include <windows.h>
#include <winhttp.h>

#include <cstdlib>

namespace vestroia::http
{
    Response Send(const Request& request)
    {
        Response r;
        std::wstring url = Widen(request.url);
        URL_COMPONENTS parts = { sizeof(parts) };
        wchar_t host[256];
        parts.lpszHostName = host;
        parts.dwHostNameLength = 256;
        parts.dwUrlPathLength = DWORD(-1);
        if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts))
            return r;
        bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
        if (!secure && wcscmp(host, L"127.0.0.1") != 0)
            return r;
        HINTERNET session = WinHttpOpen(L"ProjectVestroia-launcher", secure ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY,
                                        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session)
            return r;
        int t = int(request.timeoutMs);
        WinHttpSetTimeouts(session, t, t, t, t);
        HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
        std::wstring path = parts.lpszUrlPath && *parts.lpszUrlPath ? parts.lpszUrlPath : L"/";
        HINTERNET h = connect ? WinHttpOpenRequest(connect, Widen(request.method).c_str(), path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                   WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0)
                              : nullptr;
        if (h)
        {
            std::wstring headers;
            for (auto& [name, value] : request.headers)
            {
                headers += Widen(name) + L": " + Widen(value) + L"\r\n";
                if (_stricmp(name.c_str(), "Authorization") == 0)
                {
                    DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER; // the token must not reach another host
                    WinHttpSetOption(h, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof(never));
                }
            }
            DWORD status = 0, size = sizeof(status);
            if (WinHttpSendRequest(h, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(), DWORD(headers.size()),
                                   request.body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(request.body.data()), DWORD(request.body.size()),
                                   DWORD(request.body.size()), 0) &&
                WinHttpReceiveResponse(h, nullptr) &&
                WinHttpQueryHeaders(h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
            {
                r.status = int(status);
                DWORD length = 0, lengthSize = sizeof(length);
                bool known = WinHttpQueryHeaders(h, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &length, &lengthSize,
                                                 WINHTTP_NO_HEADER_INDEX) != FALSE;
                std::vector<char> buffer(64 * 1024);
                for (;;)
                {
                    DWORD n = 0;
                    if (!WinHttpReadData(h, buffer.data(), DWORD(buffer.size()), &n))
                        break;
                    if (!n)
                    {
                        r.complete = !known || r.body.size() == length;
                        break;
                    }
                    if (r.body.size() + n > request.maxBytes)
                        break;
                    r.body.append(buffer.data(), n);
                }
            }
            WinHttpCloseHandle(h);
        }
        if (connect)
            WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return r;
    }

    std::string UrlEncode(const std::string& text)
    {
        static const char* digits = "0123456789ABCDEF";
        std::string out;
        for (unsigned char c : text)
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
                out += char(c);
            else
                out += '%', out += digits[c >> 4], out += digits[c & 15];
        return out;
    }
}

namespace vestroia::json
{
    namespace
    {
        struct Parser
        {
            const char *p, *end;

            void Space()
            {
                while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
                    p++;
            }
            bool Word(const char* word)
            {
                size_t n = strlen(word);
                if (size_t(end - p) < n || memcmp(p, word, n) != 0)
                    return false;
                p += n;
                return true;
            }
            bool Hex4(uint32_t& v)
            {
                v = 0;
                if (end - p < 4)
                    return false;
                for (int i = 0; i < 4; i++, p++)
                {
                    char c = *p;
                    int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                    if (d < 0)
                        return false;
                    v = v << 4 | uint32_t(d);
                }
                return true;
            }
            static void Utf8(std::string& s, uint32_t c)
            {
                if (c < 0x80)
                    s += char(c);
                else if (c < 0x800)
                    s += char(0xC0 | c >> 6), s += char(0x80 | (c & 63));
                else if (c < 0x10000)
                    s += char(0xE0 | c >> 12), s += char(0x80 | (c >> 6 & 63)), s += char(0x80 | (c & 63));
                else
                    s += char(0xF0 | c >> 18), s += char(0x80 | (c >> 12 & 63)), s += char(0x80 | (c >> 6 & 63)), s += char(0x80 | (c & 63));
            }
            bool String(std::string& out)
            {
                if (p >= end || *p++ != '"')
                    return false;
                while (p < end && *p != '"')
                {
                    if (*p != '\\')
                    {
                        out += *p++;
                        continue;
                    }
                    if (++p >= end)
                        return false;
                    char c = *p++;
                    uint32_t v, low;
                    switch (c)
                    {
                    case '"': case '\\': case '/': out += c; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u':
                        if (!Hex4(v))
                            return false;
                        if (v >= 0xD800 && v < 0xDC00)
                        {
                            if (!Word("\\u") || !Hex4(low) || low < 0xDC00 || low > 0xDFFF)
                                return false;
                            v = 0x10000 + ((v - 0xD800) << 10) + (low - 0xDC00);
                        }
                        Utf8(out, v);
                        break;
                    default: return false;
                    }
                }
                if (p >= end)
                    return false;
                p++;
                return true;
            }
            bool Read(Value& v, int depth)
            {
                Space();
                if (p >= end || depth > 32)
                    return false;
                switch (*p)
                {
                case '{':
                    v.type = Value::Type::Object;
                    p++;
                    Space();
                    if (p < end && *p == '}')
                        return p++, true;
                    for (;;)
                    {
                        Space();
                        v.fields.emplace_back();
                        if (!String(v.fields.back().first))
                            return false;
                        Space();
                        if (p >= end || *p++ != ':' || !Read(v.fields.back().second, depth + 1))
                            return false;
                        Space();
                        if (p >= end)
                            return false;
                        char c = *p++;
                        if (c == '}')
                            return true;
                        if (c != ',')
                            return false;
                    }
                case '[':
                    v.type = Value::Type::Array;
                    p++;
                    Space();
                    if (p < end && *p == ']')
                        return p++, true;
                    for (;;)
                    {
                        v.items.emplace_back();
                        if (!Read(v.items.back(), depth + 1))
                            return false;
                        Space();
                        if (p >= end)
                            return false;
                        char c = *p++;
                        if (c == ']')
                            return true;
                        if (c != ',')
                            return false;
                    }
                case '"':
                    v.type = Value::Type::String;
                    return String(v.text);
                case 't': v.type = Value::Type::Bool; v.boolean = true; return Word("true");
                case 'f': v.type = Value::Type::Bool; return Word("false");
                case 'n': return Word("null");
                default:
                {
                    std::string number;
                    while (p < end && number.size() < 64 && ((*p >= '0' && *p <= '9') || *p == '-' || *p == '+' || *p == '.' || *p == 'e' || *p == 'E'))
                        number += *p++;
                    char* stop = nullptr;
                    v.type = Value::Type::Number;
                    v.number = strtod(number.c_str(), &stop);
                    return !number.empty() && !*stop;
                }
                }
            }
        };
    }

    const Value& Value::operator[](const char* key) const
    {
        static const Value none;
        for (auto& [name, value] : fields)
            if (name == key)
                return value;
        return none;
    }

    bool Parse(const std::string& text, Value& out)
    {
        out = {};
        Parser parser{ text.data(), text.data() + text.size() };
        if (!parser.Read(out, 0))
        {
            out = {};
            return false;
        }
        parser.Space();
        return parser.p == parser.end;
    }

    std::string Quote(const std::string& text)
    {
        std::string out = "\"";
        for (unsigned char c : text)
            if (c == '"' || c == '\\')
                out += '\\', out += char(c);
            else if (c < 0x20)
            {
                char hex[8];
                snprintf(hex, sizeof(hex), "\\u%04x", c);
                out += hex;
            }
            else
                out += char(c);
        return out + "\"";
    }
}
