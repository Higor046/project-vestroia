// Small HTTP client (WinHTTP) and JSON reader for the launcher: GitHub downloads (update.cpp), Google (cloud.cpp).
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace vestroia::http
{
    struct Request
    {
        std::string method = "GET";
        std::string url; // https, or http to 127.0.0.1 (tests)
        std::vector<std::pair<std::string, std::string>> headers;
        std::string body;
        size_t maxBytes = 1u << 20;       // a larger answer counts as incomplete
        unsigned long timeoutMs = 15000;  // per phase (connect, send, receive)
    };
    struct Response
    {
        int status = 0;        // 0: no connection
        bool complete = false; // the whole body arrived
        std::string body;      // also for errors (APIs explain them there)
    };
    // Redirects are followed unless the request carries an Authorization header.
    Response Send(const Request& request);
    std::string UrlEncode(const std::string& text);
}

namespace vestroia::json
{
    struct Value
    {
        enum class Type { Null, Bool, Number, String, Array, Object } type = Type::Null;
        bool boolean = false;
        double number = 0;
        std::string text;
        std::vector<Value> items;
        std::vector<std::pair<std::string, Value>> fields;
        const Value& operator[](const char* key) const; // a null value when missing
        std::string Text(const char* key) const { return (*this)[key].text; }
    };
    // Strict enough for answers of an API; anything malformed or too deep gives false.
    bool Parse(const std::string& text, Value& out);
    std::string Quote(const std::string& text); // "..." with escapes
}
