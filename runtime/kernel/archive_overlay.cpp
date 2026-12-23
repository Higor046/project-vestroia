// Project Vestroia - the layer over the game's archive (see archive_overlay.h).
#include "archive_overlay.h"
#include "mod_layer.h"
#include "translation.h"
#include "../common.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace rt::archive
{
    namespace
    {
        uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
        void PutBe32(uint8_t* p, uint32_t v)
        {
            p[0] = uint8_t(v >> 24);
            p[1] = uint8_t(v >> 16);
            p[2] = uint8_t(v >> 8);
            p[3] = uint8_t(v);
        }
        size_t AlignUp(size_t v, size_t a) { return (v + a - 1) / a * a; }

        std::string Lower(std::string_view s)
        {
            std::string out(s);
            for (char& c : out)
                c = char(tolower(static_cast<unsigned char>(c)));
            return out;
        }

        std::wstring LowerName(const fs::path& p)
        {
            std::wstring s = p.filename().native();
            for (wchar_t& c : s)
                c = wchar_t(towlower(c));
            return s;
        }

        std::vector<uint8_t> ReadAt(HANDLE h, uint64_t offset, uint32_t size)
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
        };

        // Data made at its first read.
        struct Later
        {
            uint32_t at = 0, size = 0; // after kExtraBase
            std::string what;
            std::function<std::vector<uint8_t>()> make;
            std::vector<uint8_t> data;
            bool made = false;
        };

        struct Overlay
        {
            std::vector<uint8_t> index, extra;
            std::vector<Later> later; // after `extra`, in order
            uint32_t next = 0;        // where the next AddLater goes (after kExtraBase)
            bool active = false;
        };

        Overlay s_overlay;
        std::once_flag s_once;
        std::mutex s_making;
        bool s_translated = false;

        void Make(Later& l)
        {
            if (l.made)
                return;
            l.made = true;
            try
            {
                l.data = l.make();
            }
            catch (const std::exception& e)
            {
                LOGE("Archive: %s: %s", l.what.c_str(), e.what());
                l.data.clear();
            }
            if (l.data.size() != l.size)
            {
                LOGW("Archive: %s gave %zu bytes, %u expected", l.what.c_str(), l.data.size(), l.size);
                l.data.resize(l.size);
            }
            l.make = nullptr;
        }

        class IndexBuilder final : public Builder
        {
        public:
            IndexBuilder(Overlay& o, const fs::path& media) : o_(o), media_(media), arc_(media / "d00.arc") {}

            bool Open()
            {
                const HostFile index(media_ / "d00.bin");
                const uint64_t size = index.Size();
                index_ = size > 0 && size < 64u << 20 ? ReadAt(index.h, 0, uint32_t(size)) : std::vector<uint8_t>{};
                if (index_.size() < 0x20 || memcmp(index_.data(), "PAA\0", 4) != 0 || arc_.Size() == 0 || arc_.Size() > kExtraBase)
                {
                    LOGW("Archive: unexpected game archive, translation and mods are off");
                    return false;
                }
                count_ = Be32(&index_[8]);
                records_ = Be32(&index_[12]);
                offsets_ = Be32(&index_[16]);
                if (count_ > 0x10000 || uint64_t(records_) + count_ * 16ull > index_.size() || uint64_t(offsets_) + count_ * 4ull > index_.size())
                {
                    LOGW("Archive: unexpected archive index, translation and mods are off");
                    return false;
                }
                names_.resize(count_);
                for (uint32_t i = 0; i < count_; i++)
                {
                    const size_t at = Be32(&index_[records_ + i * 16]);
                    if (at >= index_.size())
                        continue;
                    const char* s = reinterpret_cast<const char*>(&index_[at]);
                    names_[i].assign(s, strnlen(s, index_.size() - at));
                    byName_[Lower(names_[i])].push_back(i);
                }
                return true;
            }

            void Finish()
            {
                o_.index = std::move(index_);
                o_.active = true;
            }

            const fs::path& Media() const override { return media_; }
            uint32_t Count() const override { return count_; }
            const std::string& Name(uint32_t i) const override { return names_[i]; }
            std::optional<uint32_t> Find(std::string_view name) const override
            {
                // The last of each name: menu images come as Japanese, English.
                const auto it = byName_.find(Lower(name));
                return it == byName_.end() ? std::nullopt : std::optional<uint32_t>(it->second.back());
            }
            std::vector<uint32_t> FindAll(std::string_view name) const override
            {
                const auto it = byName_.find(Lower(name));
                return it == byName_.end() ? std::vector<uint32_t>{} : it->second;
            }
            uint32_t SizeOf(uint32_t i) const override { return Be32(&index_[records_ + i * 16 + 4]); }
            uint32_t OffsetOf(uint32_t i) const override { return Be32(&index_[offsets_ + i * 4]); }
            std::vector<uint8_t> ReadArchive(uint32_t offset, uint32_t size) const override
            {
                return size < 64u << 20 ? ReadAt(arc_.h, offset, size) : std::vector<uint8_t>{};
            }
            std::vector<uint8_t> Current(uint32_t i) override
            {
                const uint32_t offset = OffsetOf(i), size = SizeOf(i);
                if (offset < kExtraBase)
                    return ReadArchive(offset, size);
                const uint32_t at = offset - kExtraBase;
                if (at + uint64_t(size) <= o_.extra.size())
                    return { o_.extra.begin() + at, o_.extra.begin() + at + size };
                for (Later& l : o_.later)
                    if (l.at == at)
                    {
                        Make(l);
                        return l.data;
                    }
                return {};
            }
            void Set(uint32_t i, uint32_t offset, uint32_t size) override
            {
                PutBe32(&index_[records_ + i * 16 + 4], size);
                PutBe32(&index_[offsets_ + i * 4], offset);
            }
            uint32_t Add(std::vector<uint8_t> data) override
            {
                // `extra` comes first and the data made later after it: move those along.
                const uint32_t at = uint32_t(o_.extra.size());
                const size_t grow = AlignUp(data.size(), kSector);
                o_.extra.insert(o_.extra.end(), data.begin(), data.end());
                o_.extra.resize(at + grow);
                if (grow && !o_.later.empty())
                    for (uint32_t i = 0; i < count_; i++)
                        if (const uint32_t offset = OffsetOf(i); offset >= kExtraBase && offset - kExtraBase >= at)
                            Set(i, offset + uint32_t(grow), SizeOf(i));
                for (Later& l : o_.later)
                    l.at += uint32_t(grow);
                o_.next = o_.later.empty() ? uint32_t(o_.extra.size()) : o_.next + uint32_t(grow);
                return kExtraBase + at;
            }
            uint32_t AddLater(uint32_t size, std::string what, std::function<std::vector<uint8_t>()> make) override
            {
                Later l;
                l.at = std::max<uint32_t>(o_.next, uint32_t(o_.extra.size()));
                l.size = size;
                l.what = std::move(what);
                l.make = std::move(make);
                o_.next = uint32_t(AlignUp(size_t(l.at) + size, kSector));
                o_.later.push_back(std::move(l));
                return kExtraBase + o_.later.back().at;
            }

        private:
            Overlay& o_;
            fs::path media_;
            HostFile arc_;
            std::vector<uint8_t> index_;
            uint32_t count_ = 0, records_ = 0, offsets_ = 0;
            std::vector<std::string> names_;
            std::unordered_map<std::string, std::vector<uint32_t>> byName_;
        };

        void Build(const fs::path& media)
        {
            IndexBuilder b(s_overlay, media);
            if (!b.Open())
                return;
            s_translated = translation::Apply(b);
            modlayer::Apply(b);
            b.Finish();
        }
    }

    Source Classify(const fs::path& hostPath)
    {
        const std::wstring name = LowerName(hostPath);
        return name == L"d00.bin" ? Source::Index : name == L"d00.arc" ? Source::Archive : Source::None;
    }

    fs::path Redirect(const fs::path& hostPath)
    {
        // The translation's loose files are decided with the archive (set once, by the read of the index at boot).
        const fs::path translated = s_translated ? translation::Redirect(hostPath) : hostPath;
        return modlayer::Redirect(translated);
    }

    bool Read(Source source, const fs::path& hostPath, uint64_t offset, void* dst, uint32_t length, uint32_t& read)
    {
        if (source == Source::None || (source == Source::Archive && offset < kExtraBase))
            return false;
        std::call_once(s_once, [&] {
            try
            {
                Build(hostPath.parent_path());
            }
            catch (const std::exception& e)
            {
                LOGE("Archive: %s", e.what());
                s_overlay = {};
                s_translated = false;
            }
        });
        if (!s_overlay.active)
            return false;
        if (source == Source::Archive)
            offset -= kExtraBase;
        const std::vector<uint8_t>* from = source == Source::Index ? &s_overlay.index : &s_overlay.extra;
        if (source == Source::Archive && offset >= s_overlay.extra.size())
            for (Later& l : s_overlay.later)
                if (offset >= l.at && offset - l.at < AlignUp(l.size, kSector))
                {
                    const std::lock_guard lock(s_making);
                    Make(l);
                    from = &l.data;
                    offset -= l.at;
                    break;
                }
        const std::vector<uint8_t>& data = *from;
        read = offset < data.size() ? uint32_t(std::min<uint64_t>(length, data.size() - offset)) : 0;
        if (read)
            memcpy(dst, data.data() + offset, read);
        return true;
    }
}
