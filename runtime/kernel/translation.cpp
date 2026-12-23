// Project Vestroia - Brazilian Portuguese in the place of the game's Swedish (see translation.h).
#include "translation.h"
#include "archive_overlay.h"
#include "../common.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace fs = std::filesystem;

extern int lzxDecompress(const void* lzxData, size_t lzxLength, void* dst, size_t dstLength, uint32_t windowSize,
                         void* windowData, size_t windowDataLength); // XenonUtils

namespace rt::gpu::embedded { extern const char pt_br_txt[]; } // config/lang/pt-BR.txt

namespace rt::translation
{
    static uint16_t Be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
    static uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
    static void PutBe16(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
    static void PutBe32(uint8_t* p, uint32_t v) { PutBe16(p, v >> 16); PutBe16(p + 2, v); }
    static size_t AlignUp(size_t v, size_t a) { return (v + a - 1) / a * a; }

    // ----------------------------------------------------------------------------------------------------------
    // Texts
    // ----------------------------------------------------------------------------------------------------------
    Texts ParseTexts(std::string_view in)
    {
        Texts out;
        if (in.starts_with("\xEF\xBB\xBF"))
            in.remove_prefix(3);
        while (!in.empty())
        {
            const size_t end = in.find('\n');
            std::string_view line = in.substr(0, end);
            in.remove_prefix(end == std::string_view::npos ? in.size() : end + 1);
            if (line.ends_with('\r'))
                line.remove_suffix(1);
            const size_t tab = line.find('\t');
            if (line.empty() || line[0] == '#' || tab == std::string_view::npos)
                continue;
            std::string text;
            for (size_t i = tab + 1; i < line.size(); i++)
            {
                if (line[i] == '\\' && i + 1 < line.size())
                    text += line[++i] == 'n' ? '\n' : line[i];
                else if (line[i] == '{' && i + 5 < line.size() && line[i + 5] == '}')
                {
                    const unsigned c = unsigned(strtoul(std::string(line.substr(i + 1, 4)).c_str(), nullptr, 16));
                    const char utf8[] = { char(0xE0 | c >> 12), char(0x80 | (c >> 6 & 63)), char(0x80 | (c & 63)) };
                    text.append(utf8, 3); // the markers are U+E000 and up: always 3 bytes
                    i += 5;
                }
                else
                    text += line[i];
            }
            const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
            std::u16string wide(size_t(std::max(n, 0)), u'\0');
            if (n > 0)
                MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), reinterpret_cast<wchar_t*>(wide.data()), n);
            out[std::string(line.substr(0, tab))] = std::move(wide);
        }
        return out;
    }

    // Text file: "PAR\2", u32 2, u32 sections, u32, u32 offsets[], 32-byte names[], then the sections.
    // Section: "pastrtbl", u32 1, u32 strings, u32 offset table, u32 length table (u16 each), zeros; the strings are
    // UTF-16 big endian, zero-terminated, each on a 16-byte boundary. Positions are relative to the section.
    std::vector<uint8_t> BuildTextFile(std::span<const uint8_t> in, const Texts& texts, size_t* used)
    {
        if (used)
            *used = 0;
        if (in.size() < 0x20 || memcmp(in.data(), "PAR\2", 4) != 0)
            return {};
        const uint32_t sections = Be32(&in[8]);
        if (sections == 0 || sections > 64)
            return {};
        const size_t names = AlignUp(0x10 + size_t(sections) * 4, 16);
        if (names + sections * 32 > in.size())
            return {};
        const size_t first = Be32(&in[0x10]);
        if (first < names + sections * 32 || first > in.size())
            return {};

        std::vector<uint8_t> out(in.begin(), in.begin() + first);
        for (uint32_t s = 0; s < sections; s++)
        {
            const size_t base = Be32(&in[0x10 + s * 4]);
            if (base + 0x20 > in.size() || memcmp(&in[base], "pastrtbl", 8) != 0)
                return {};
            const uint8_t* sec = &in[base];
            const size_t size = in.size() - base;
            const size_t count = Be32(sec + 12), offsets = Be32(sec + 16), lengths = Be32(sec + 20);
            if (count == 0 || count > 0xFFFF || offsets + count * 4 > size || lengths + count * 2 > size)
                return {};
            const size_t strings = Be32(sec + offsets);
            if (strings > size || strings < offsets + count * 4 || strings < lengths + count * 2)
                return {};
            std::string name(reinterpret_cast<const char*>(&in[names + s * 32]), 32);
            name.resize(std::min(name.size(), name.find_first_of(std::string_view(".\0", 2)))); // without ".pastbl"

            out.resize(AlignUp(out.size(), 0x80));
            const size_t start = out.size();
            PutBe32(&out[0x10 + s * 4], uint32_t(start));
            out.insert(out.end(), sec, sec + strings); // header and tables
            for (size_t i = 0; i < count; i++)
            {
                std::u16string text;
                const auto it = texts.find(name + "." + std::to_string(i));
                if (it != texts.end() && it->second.size() <= 0xFFFF)
                {
                    text = it->second;
                    if (used)
                        ++*used;
                }
                else
                {
                    const size_t at = Be32(sec + offsets + i * 4), n = Be16(sec + lengths + i * 2);
                    if (at + n * 2 > size)
                        return {};
                    text.resize(n);
                    for (size_t k = 0; k < n; k++)
                        text[k] = char16_t(Be16(sec + at + k * 2));
                }
                const size_t pos = out.size();
                out.resize(start + AlignUp(pos - start + (text.size() + 1) * 2, 16));
                for (size_t k = 0; k < text.size(); k++)
                    PutBe16(&out[pos + k * 2], text[k]);
                PutBe32(&out[start + offsets + i * 4], uint32_t(pos - start));
                PutBe16(&out[start + lengths + i * 2], uint32_t(text.size()));
            }
        }
        out.resize(AlignUp(out.size(), 0x80));
        return out;
    }

    // ----------------------------------------------------------------------------------------------------------
    // XMemCompress: 0FF512EE, ..., u32 window (+16), u64 unpacked size (+24), u32 block size (+40), then blocks of
    // { u32 bytes, LZX chunks }; a chunk is { u16 bytes } or { FF, u16 unpacked, u16 bytes }.
    // ----------------------------------------------------------------------------------------------------------
    std::vector<uint8_t> Unpack(std::span<const uint8_t> in)
    {
        if (in.size() < 48 || Be32(&in[0]) != 0x0FF512EE)
            return {};
        const uint32_t window = Be32(&in[16]), total = Be32(&in[28]), blockSize = Be32(&in[40]);
        if (Be32(&in[24]) != 0 || total == 0 || total > 64u << 20 || blockSize == 0 || window < 0x8000 || window > 1u << 21)
            return {};
        std::vector<uint8_t> out(total), lzx;
        size_t p = 48, done = 0;
        while (done < total)
        {
            if (p + 4 > in.size())
                return {};
            const size_t end = p + 4 + Be32(&in[p]);
            const size_t want = std::min<size_t>(blockSize, total - done);
            if (end > in.size())
                return {};
            p += 4;
            lzx.clear();
            for (size_t left = want; left > 0;)
            {
                size_t plain = 0x8000, bytes = 0;
                if (p + 5 > end)
                    return {};
                if (in[p] == 0xFF) { plain = Be16(&in[p + 1]); bytes = Be16(&in[p + 3]); p += 5; }
                else { bytes = Be16(&in[p]); p += 2; }
                if (bytes == 0 || plain == 0 || p + bytes > end)
                    return {};
                lzx.insert(lzx.end(), in.begin() + p, in.begin() + p + bytes);
                p += bytes;
                left -= std::min(left, plain);
            }
            lzx.resize(lzx.size() + 16); // the decoder reads a little ahead
            if (lzxDecompress(lzx.data(), lzx.size(), &out[done], want, window, nullptr, 0) != 0)
                return {};
            done += want;
            p = end;
        }
        return out;
    }

    // ----------------------------------------------------------------------------------------------------------
    // Archive (the first stage of archive_overlay.cpp)
    // ----------------------------------------------------------------------------------------------------------
    static std::vector<uint8_t> ReadAt(HANDLE h, uint64_t offset, uint32_t size)
    {
        std::vector<uint8_t> out(size);
        OVERLAPPED ov{};
        ov.Offset = uint32_t(offset);
        ov.OffsetHigh = uint32_t(offset >> 32);
        DWORD read = 0;
        if (!ReadFile(h, out.data(), size, &read, &ov) || read != size)
            out.clear();
        return out;
    }

    struct HostFile
    {
        HANDLE h;
        explicit HostFile(const fs::path& path)
            : h(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)) {}
        HostFile(const HostFile&) = delete;
        ~HostFile()
        {
            if (h != INVALID_HANDLE_VALUE)
                CloseHandle(h);
        }
        uint64_t Size() const
        {
            LARGE_INTEGER size{};
            return h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &size) ? uint64_t(size.QuadPart) : 0;
        }
        std::vector<uint8_t> All() const
        {
            const uint64_t size = Size();
            return size > 0 && size < 64u << 20 ? ReadAt(h, 0, uint32_t(size)) : std::vector<uint8_t>{};
        }
    };

    bool Apply(archive::Builder& b)
    {
        // Texts. Without them there is no Portuguese, and Swedish stays as it is.
        const auto english = b.Find("font/common_English.txb"), swedish = b.Find("font/common_Swedish.txb");
        if (!english || !swedish)
        {
            LOGW("Translation: text files not found, Portuguese is off");
            return false;
        }
        Texts texts;
        wchar_t other[MAX_PATH]{}; // another text file, to try a translation without building
        if (GetEnvironmentVariableW(L"BAKUGAN_LANG_FILE", other, MAX_PATH))
        {
            const auto data = HostFile(other).All();
            texts = ParseTexts({ reinterpret_cast<const char*>(data.data()), data.size() });
        }
        else
            texts = ParseTexts(gpu::embedded::pt_br_txt);
        size_t used = 0;
        const auto built = BuildTextFile(b.Current(*english), texts, &used);
        if (built.empty())
        {
            LOGW("Translation: unexpected text file, Portuguese is off");
            return false;
        }
        const uint32_t builtSize = uint32_t(built.size());
        b.Set(*swedish, b.Add(built), builtSize);

        // Voices, intro video and images with words: the English ones.
        uint32_t redirected = 0, screens = 0, pictures = 0;
        std::optional<std::pair<uint32_t, uint32_t>> screen; // offset and size of the new language screen
        const auto font = b.Find("font/font.bin");
        const uint32_t fontAt = font ? b.OffsetOf(*font) : 0, fontSize = font ? b.SizeOf(*font) : 0;
        const fs::path arcPath = b.Media() / "d00.arc";
        for (uint32_t i = 0; i < b.Count(); i++)
        {
            const std::string& n = b.Name(i);
            std::string from;
            if (n.starts_with("sound/swedish/"))
                from = "sound/english/" + n.substr(14);
            else if (n == "movie/intro_4_3_swe.pam")
                from = "movie/intro_4_3_eng.pam";
            else if (n.starts_with("spani/") && n.ends_with("_swe.dat"))
                from = n.substr(0, n.size() - 8) + ".dat";
            else if (n == "spani/Language_set/Language_set.dat")
            {
                if (!screen)
                {
                    auto data = Unpack(b.Current(i));
                    if (data.empty() || !PatchLanguageScreen(data))
                    {
                        LOGW("Translation: language screen not changed");
                        screen.emplace(b.OffsetOf(i), b.SizeOf(i));
                    }
                    else
                    {
                        const uint32_t size = uint32_t(data.size());
                        screen.emplace(b.Add(std::move(data)), size);
                    }
                }
                b.Set(i, screen->first, screen->second);
                screens++;
                continue;
            }
            else
                continue;
            const auto it = b.Find(from);
            if (!it)
                continue;
            const uint32_t packedAt = b.OffsetOf(*it), packedSize = b.SizeOf(*it);
            if (HasWords(from))
                if (const auto head = b.ReadArchive(packedAt, 48); head.size() == 48 && Be32(&head[0]) == 0x0FF512EE && Be32(&head[28]) <= 64u << 20)
                {
                    // An image with words: drawn again the first time the game reads it.
                    const uint32_t size = Be32(&head[28]);
                    b.Set(i, b.AddLater(size, from, [from, packedAt, packedSize, fontAt, fontSize, arcPath, size] {
                        const HostFile arc(arcPath);
                        std::vector<uint8_t> data = Unpack(ReadAt(arc.h, packedAt, packedSize));
                        if (data.size() != size)
                        {
                            LOGE("Translation: %s could not be unpacked", from.c_str());
                            return std::vector<uint8_t>(size, 0);
                        }
                        static std::vector<uint8_t> s_font; // font/font.bin, unpacked when first needed (one image at a time)
                        if (s_font.empty() && fontSize && fontSize < 64u << 20)
                            s_font = Unpack(ReadAt(arc.h, fontAt, fontSize));
                        const auto englishData = data;
                        if (PatchWords(from, data, s_font))
                            LOGI("Translation: words of %s written", from.c_str());
                        else
                        {
                            LOGW("Translation: %s stays in English", from.c_str());
                            data = englishData;
                        }
                        return data;
                    }), size);
                    pictures++;
                    continue;
                }
            b.Set(i, packedAt, packedSize);
            redirected++;
        }
        LOGI("Translation: Portuguese in the place of Swedish - %zu texts (%zu in the file), %u files from English, %u language screens, %u images with words",
             used, texts.size(), redirected, screens, pictures);
        return true;
    }

    std::vector<uint8_t> GameFile(const fs::path& media, std::string_view name)
    {
        const std::vector<uint8_t> index = HostFile(media / "d00.bin").All();
        if (index.size() < 0x20 || memcmp(index.data(), "PAA\0", 4) != 0)
            return {};
        const uint32_t count = Be32(&index[8]), records = Be32(&index[12]), offsets = Be32(&index[16]);
        if (count > 0x10000 || uint64_t(records) + count * 16ull > index.size() || uint64_t(offsets) + count * 4ull > index.size())
            return {};
        for (uint32_t i = count; i-- > 0;) // the last of each name
        {
            const size_t at = Be32(&index[records + i * 16]), size = Be32(&index[records + i * 16 + 4]);
            if (at + name.size() >= index.size() || memcmp(&index[at], name.data(), name.size()) != 0 || index[at + name.size()] || size >= 64u << 20)
                continue;
            auto data = ReadAt(HostFile(media / "d00.arc").h, Be32(&index[offsets + i * 4]), uint32_t(size));
            return data.size() >= 4 && Be32(data.data()) == 0x0FF512EE ? Unpack(data) : data;
        }
        return {};
    }

    static std::wstring LowerName(const fs::path& p)
    {
        std::wstring s = p.filename().native();
        for (wchar_t& c : s)
            c = wchar_t(towlower(c));
        return s;
    }

    fs::path Redirect(const fs::path& hostPath)
    {
        const fs::path folder = hostPath.parent_path();
        fs::path english;
        if (LowerName(hostPath) == L"intro_4_3_swe.pam")
            english = folder / "intro_4_3_eng.pam";
        else if (LowerName(folder) == L"swedish" && LowerName(folder.parent_path()) == L"sound")
            english = folder.parent_path() / "english" / hostPath.filename();
        std::error_code ec;
        return !english.empty() && fs::exists(english, ec) ? english : hostPath;
    }
}
