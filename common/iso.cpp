// XDVDFS (Xbox / Xbox 360 disc file system) extraction of the player's own disc image.
#include "vestroia.h"

#include <cstring>
#include <set>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace vestroia
{
    namespace
    {
        constexpr uint64_t kSector = 2048;
        // Game partition offsets: plain XISO, XGD3, XGD2, XGD1.
        constexpr uint64_t kPartitions[] = { 0, 0x2080000, 0xFD90000, 0x18300000 };

        struct FileEntry { fs::path rel; uint64_t offset; uint64_t size; };

        struct Image
        {
            HANDLE file = INVALID_HANDLE_VALUE;
            uint64_t size = 0;
            uint64_t partition = 0;
            ~Image() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }

            bool Read(uint64_t offset, void* buffer, uint32_t bytes) const
            {
                OVERLAPPED o = {};
                o.Offset = DWORD(offset);
                o.OffsetHigh = DWORD(offset >> 32);
                DWORD got = 0;
                return ReadFile(file, buffer, bytes, &got, &o) && got == bytes;
            }
        };

        // Names come from an untrusted file: only plain names (no separators, no "..", printable ASCII).
        bool SafeName(const std::string& name)
        {
            if (name.empty() || name == "." || name == "..")
                return false;
            for (char c : name)
                if (uint8_t(c) < 0x20 || uint8_t(c) > 0x7E || strchr("\\/:*?\"<>|", c))
                    return false;
            return true;
        }

        bool WalkDirectory(const Image& image, uint32_t sector, uint32_t size, const fs::path& rel, std::vector<FileEntry>& files,
                           std::vector<fs::path>& dirs, int depth, std::string& error)
        {
            if (depth > 32 || size > (64u << 20))
            {
                error = "directory tree too deep or too large";
                return false;
            }
            if (size == 0)
                return true;
            std::vector<uint8_t> table((size + kSector - 1) / kSector * kSector);
            if (!image.Read(image.partition + uint64_t(sector) * kSector, table.data(), uint32_t(table.size())))
            {
                error = "cannot read a directory table";
                return false;
            }
            // Binary tree of entries; left/right are offsets in 4-byte units (0 = none).
            std::vector<uint32_t> stack = { 0 };
            std::set<uint32_t> seen;
            while (!stack.empty())
            {
                uint32_t at = stack.back();
                stack.pop_back();
                if (at + 14 > size || !seen.insert(at).second)
                    continue;
                const uint8_t* e = table.data() + at;
                uint16_t left, right;
                uint32_t start, length;
                memcpy(&left, e, 2);
                memcpy(&right, e + 2, 2);
                memcpy(&start, e + 4, 4);
                memcpy(&length, e + 8, 4);
                uint8_t attributes = e[12], nameLength = e[13];
                if (left == 0xFFFF && right == 0xFFFF)
                    continue; // padding / empty directory
                if (at + 14 + nameLength > size)
                    continue;
                std::string name(reinterpret_cast<const char*>(e + 14), nameLength);
                if (left)
                    stack.push_back(uint32_t(left) * 4);
                if (right)
                    stack.push_back(uint32_t(right) * 4);
                if (!SafeName(name))
                {
                    error = "unsafe file name in the image";
                    return false;
                }
                fs::path child = rel / name;
                if (attributes & 0x10)
                {
                    dirs.push_back(child);
                    if (!WalkDirectory(image, start, length, child, files, dirs, depth + 1, error))
                        return false;
                }
                else
                {
                    uint64_t offset = image.partition + uint64_t(start) * kSector;
                    if (offset + length > image.size)
                    {
                        error = "file outside the image (truncated ISO?)";
                        return false;
                    }
                    files.push_back({ child, offset, length });
                }
            }
            return true;
        }

        bool OpenImage(const fs::path& iso, Image& image, uint32_t& rootSector, uint32_t& rootSize, std::string& error)
        {
            image.file = CreateFileW(iso.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (image.file == INVALID_HANDLE_VALUE)
            {
                error = "cannot open the file";
                return false;
            }
            LARGE_INTEGER size;
            GetFileSizeEx(image.file, &size);
            image.size = uint64_t(size.QuadPart);
            for (uint64_t partition : kPartitions)
            {
                uint8_t header[28];
                if (partition + 32 * kSector + sizeof(header) > image.size || !image.Read(partition + 32 * kSector, header, sizeof(header)))
                    continue;
                if (memcmp(header, "MICROSOFT*XBOX*MEDIA", 20) == 0)
                {
                    image.partition = partition;
                    memcpy(&rootSector, header + 20, 4);
                    memcpy(&rootSize, header + 24, 4);
                    return true;
                }
            }
            error = "not an Xbox 360 disc image (no XDVDFS volume found)";
            return false;
        }
    }

    bool ExtractIso(const fs::path& iso, const fs::path& out, ExtractProgress* progress, std::string& error)
    {
        Image image;
        uint32_t rootSector = 0, rootSize = 0;
        if (!OpenImage(iso, image, rootSector, rootSize, error))
            return false;
        std::vector<FileEntry> files;
        std::vector<fs::path> dirs;
        if (!WalkDirectory(image, rootSector, rootSize, {}, files, dirs, 0, error))
            return false;
        bool hasXex = false;
        uint64_t total = 0;
        for (const FileEntry& f : files)
        {
            total += f.size;
            hasXex |= f.rel == "default.xex";
        }
        if (!hasXex)
        {
            error = "default.xex not found in the image (not an Xbox 360 game disc?)";
            return false;
        }
        std::error_code ec;
        fs::create_directories(out, ec);
        ULARGE_INTEGER freeBytes = {};
        if (GetDiskFreeSpaceExW(out.c_str(), &freeBytes, nullptr, nullptr) && freeBytes.QuadPart < total + (256ull << 20))
        {
            error = "not enough disk space (" + std::to_string(total >> 20) + " MB needed)";
            return false;
        }
        if (progress)
        {
            progress->total = total;
            progress->done = 0;
        }
        for (const fs::path& d : dirs)
            fs::create_directories(out / d, ec);
        std::vector<uint8_t> buffer(4u << 20);
        for (const FileEntry& f : files)
        {
            if (progress)
            {
                std::lock_guard lock(progress->mutex);
                progress->current = f.rel.string();
            }
            HANDLE h = CreateFileW((out / f.rel).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE)
            {
                error = "cannot create " + f.rel.string();
                return false;
            }
            bool ok = true;
            for (uint64_t copied = 0; copied < f.size && ok;)
            {
                uint32_t n = uint32_t(std::min<uint64_t>(buffer.size(), f.size - copied));
                DWORD written = 0;
                if (!image.Read(f.offset + copied, buffer.data(), n) || !WriteFile(h, buffer.data(), n, &written, nullptr) || written != n)
                {
                    error = "read/write error on " + f.rel.string();
                    ok = false;
                }
                copied += n;
                if (progress)
                {
                    progress->done += n;
                    if (progress->cancel)
                    {
                        error = "cancelled";
                        ok = false;
                    }
                }
            }
            CloseHandle(h);
            if (!ok)
                return false;
        }
        return true;
    }

    bool InstallFromIso(const fs::path& iso, const fs::path& root, ExtractProgress* progress, std::string& error)
    {
        std::error_code ec;
        fs::path partial = root / "game.partial";
        fs::remove_all(partial, ec);
        fs::remove_all(root / "game.old", ec);
        if (!ExtractIso(iso, partial, progress, error))
        {
            fs::remove_all(partial, ec);
            return false;
        }
        if (progress)
        {
            std::lock_guard lock(progress->mutex);
            progress->current = "...";
        }
        return PromoteGameFolder(root, error);
    }

    bool PromoteGameFolder(const fs::path& root, std::string& error)
    {
        std::error_code ec;
        fs::path partial = root / "game.partial", target = root / "game", old = root / "game.old";
        fs::remove_all(old, ec);
        // Something else may have emptied the folder meanwhile (a browser cleaning its temp folder).
        if (!fs::exists(partial / "default.xex", ec))
        {
            error = "the extracted files disappeared from " + root.string() + " (temporary folder cleaned?)";
            return false;
        }
        // Keep the previous install until the new one is in place.
        bool hadOld = fs::exists(target, ec);
        if (hadOld)
        {
            fs::rename(target, old, ec);
            if (ec)
            {
                error = "cannot replace the game folder (a file in it is open?): " + ec.message();
                fs::remove_all(partial, ec);
                return false;
            }
        }
        fs::rename(partial, target, ec);
        if (ec || !fs::exists(target / "default.xex", ec))
        {
            error = "cannot rename game.partial to game: " + ec.message();
            if (hadOld)
                fs::rename(old, target, ec);
            return false;
        }
        if (hadOld)
            fs::remove_all(old, ec);
        return true;
    }
}
