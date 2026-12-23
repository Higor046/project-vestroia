// Project Vestroia - the layer over the game's archive (media\d00.bin = index, d00.arc = data) and its loose files.
// The player's files are never changed: while the game reads them, some entries are answered with other data. Built
// once, at the first read of the archive, by stages in order (the later one wins):
//   1. the Brazilian Portuguese translation, in the place of Swedish (translation.cpp);
//   2. the active mods (mod_layer.cpp, common/mods.h).
// A replaced entry points past the end of the real archive (kExtraBase and up); reads from there are answered from
// memory, with data made now or at its first read.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rt::archive
{
    namespace fs = std::filesystem;
    constexpr uint32_t kExtraBase = 0xC0000000, kSector = 2048;

    enum class Source : uint8_t { None, Index, Archive };

    // For a host file being opened: whether reads of it have to go through Read().
    Source Classify(const fs::path& hostPath);
    // Loose files: the file to open in the place of this one (translation, then mods); other paths come back unchanged.
    fs::path Redirect(const fs::path& hostPath);
    // Answers a read that the layer replaces. False: read the real file.
    bool Read(Source source, const fs::path& hostPath, uint64_t offset, void* dst, uint32_t length, uint32_t& read);

    // What a stage sees and changes while the layer is built.
    class Builder
    {
    public:
        virtual ~Builder() = default;
        virtual const fs::path& Media() const = 0; // the folder with d00.bin
        virtual uint32_t Count() const = 0;
        virtual const std::string& Name(uint32_t entry) const = 0;
        // The last entry with this name (case ignored, '/' separated), if any.
        virtual std::optional<uint32_t> Find(std::string_view name) const = 0;
        // Every entry with this name. 220 names are in the index more than once, and the game's search (a binary tree,
        // docs/MODDING.md) reaches sometimes the first, sometimes the last: replace them all.
        virtual std::vector<uint32_t> FindAll(std::string_view name) const = 0;
        virtual uint32_t SizeOf(uint32_t entry) const = 0;
        virtual uint32_t OffsetOf(uint32_t entry) const = 0;
        // Bytes of the real archive.
        virtual std::vector<uint8_t> ReadArchive(uint32_t offset, uint32_t size) const = 0;
        // What the entry holds now (the original or what an earlier stage put there), as stored (maybe packed).
        virtual std::vector<uint8_t> Current(uint32_t entry) = 0;
        // Points the entry at `offset` (of the real archive or one returned below) with `size` bytes.
        virtual void Set(uint32_t entry, uint32_t offset, uint32_t size) = 0;
        // Data for the game, made now. Returns its offset for Set().
        virtual uint32_t Add(std::vector<uint8_t> data) = 0;
        // Data for the game, made at its first read (`make` must give `size` bytes; it is padded or cut if not).
        virtual uint32_t AddLater(uint32_t size, std::string what, std::function<std::vector<uint8_t>()> make) = 0;
    };
}
