// File system: Nt*File imports backed by host files.
#include "objects.h"
#include "thread.h"
#include "../hooks/subtitles.h"
#include "archive_overlay.h"
#include "../memory.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <mutex>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace fs = std::filesystem;
using namespace rt;

namespace rt
{
    std::string ReadObjectAttributesName(uint32_t objectAttributes);
    std::string ReadAnsiString(uint32_t ansiString);

    fs::path g_gameRoot;
    fs::path g_userRoot;

    struct FileObject : KernelObject
    {
        const char* TypeName() const override { return "file"; }
        HANDLE host = INVALID_HANDLE_VALUE;
        fs::path hostPath;
        std::string guestPath;
        bool isDirectory = false;
        uint64_t position = 0;
        archive::Source translated = archive::Source::None;
        // directory enumeration
        std::vector<fs::directory_entry> entries;
        size_t enumIndex = 0;
        bool enumStarted = false;

        ~FileObject() override
        {
            if (host != INVALID_HANDLE_VALUE)
                ::CloseHandle(host);
            if (header)
                FreeSystem(header);
        }
    };

    static std::mutex s_linkMutex;
    static std::map<std::string, std::string> s_symlinks; // lowercase "\??\game:" -> "\device\cdrom0"
    static std::map<std::string, fs::path> s_mounts;      // lowercase "save" -> host directory

    static std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(tolower(c)); });
        return s;
    }

    // Resolves a guest path to a host path. Returns empty path if the device is unknown.
    fs::path ResolveGuestPath(std::string path)
    {
        std::replace(path.begin(), path.end(), '/', '\\');

        // apply symbolic links (longest prefix first)
        for (int depth = 0; depth < 8; depth++)
        {
            std::lock_guard lock(s_linkMutex);
            std::string lower = Lower(path);
            bool changed = false;
            for (auto it = s_symlinks.rbegin(); it != s_symlinks.rend(); ++it)
            {
                const std::string& from = it->first;
                std::string bare = from.rfind("\\??\\", 0) == 0 ? from.substr(4) : from;
                for (const std::string& f : { from, bare })
                {
                    if (lower.rfind(f, 0) == 0 && (lower.size() == f.size() || lower[f.size()] == '\\' || f.back() == ':'))
                    {
                        path = it->second + path.substr(f.size());
                        changed = true;
                        break;
                    }
                }
                if (changed)
                    break;
            }
            if (!changed)
                break;
        }

        std::string lower = Lower(path);
        if (lower.rfind("\\??\\", 0) == 0)
        {
            path = path.substr(4);
            lower = lower.substr(4);
        }

        struct Device { const char* prefix; fs::path* root; const char* sub; };
        static const Device devices[] = {
            { "\\device\\cdrom0", &g_gameRoot, nullptr },
            { "game:", &g_gameRoot, nullptr },
            { "d:", &g_gameRoot, nullptr },
            { "\\device\\harddisk0\\partition1", &g_userRoot, "hdd" },
            { "\\device\\harddisk0\\partition0", &g_userRoot, "hdd" },
            { "\\device\\harddisk0\\cache0", &g_userRoot, "cache" },
            { "\\device\\harddisk0\\cache1", &g_userRoot, "cache" },
            { "\\device\\harddisk0\\systempartition", &g_userRoot, "system" },
            { "cache:", &g_userRoot, "cache" },
            { "update:", &g_userRoot, "update" },
            { "dvd:", &g_gameRoot, nullptr },
        };

        for (const auto& d : devices)
        {
            size_t n = strlen(d.prefix);
            if (lower.rfind(d.prefix, 0) == 0 && (lower.size() == n || lower[n] == '\\'))
            {
                fs::path root = d.sub ? (*d.root / d.sub) : *d.root;
                std::string rest = path.substr(n);
                while (!rest.empty() && rest[0] == '\\')
                    rest.erase(0, 1);
                return rest.empty() ? root : root / fs::path(rest);
            }
        }

        // Generic "name:\..." devices (content mounted via XamContentCreateEx, or unknown ones)
        size_t colon = lower.find(':');
        if (colon != std::string::npos && colon > 0 && lower.find('\\') > colon)
        {
            std::string dev = lower.substr(0, colon);
            std::string rest = path.substr(colon + 1);
            while (!rest.empty() && rest[0] == '\\')
                rest.erase(0, 1);
            fs::path root;
            {
                std::lock_guard lock(s_linkMutex);
                auto it = s_mounts.find(dev);
                root = it != s_mounts.end() ? it->second : g_userRoot / "devices" / dev;
            }
            return rest.empty() ? root : root / fs::path(rest);
        }

        return {};
    }

    void MountDevice(const std::string& name, const fs::path& hostDir)
    {
        std::lock_guard lock(s_linkMutex);
        s_mounts[Lower(name)] = hostDir;
        LOGI("Mounted %s: -> %s", name.c_str(), hostDir.string().c_str());
    }

    void AddSymbolicLink(const std::string& from, const std::string& to)
    {
        std::lock_guard lock(s_linkMutex);
        s_symlinks[Lower(from)] = to;
        LOGI("Symlink %s -> %s", from.c_str(), to.c_str());
    }

    // Reads into guest memory. The translation and the mods answer some reads of the game archive itself.
    static BOOL ReadHost(FileObject& f, uint64_t offset, uint32_t buffer, uint32_t length, DWORD& read)
    {
        uint32_t replaced = 0;
        if (f.translated != archive::Source::None
            && archive::Read(f.translated, f.hostPath, offset, HostWritePointer(buffer), length, replaced))
        {
            read = replaced;
            return TRUE;
        }
        OVERLAPPED ov{};
        ov.Offset = uint32_t(offset);
        ov.OffsetHigh = uint32_t(offset >> 32);
        read = 0;
        return ReadFile(f.host, HostWritePointer(buffer), length, &read, &ov);
    }

    static void SetIosb(uint32_t iosb, uint32_t status, uint32_t info)
    {
        if (iosb)
        {
            w32(iosb, status);
            w32(iosb + 4, info);
        }
    }

    static uint64_t ToU64(FILETIME ft) { return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; }

    struct HostInfo
    {
        bool exists = false;
        bool dir = false;
        uint64_t size = 0, creation = 0, access = 0, write = 0;
        uint32_t attributes = 0;
    };

    static HostInfo QueryHost(const fs::path& p)
    {
        HostInfo i;
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d))
            return i;
        i.exists = true;
        i.dir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        i.size = (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
        i.creation = ToU64(d.ftCreationTime);
        i.access = ToU64(d.ftLastAccessTime);
        i.write = ToU64(d.ftLastWriteTime);
        i.attributes = i.dir ? 0x10 : 0x80;
        if (d.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
            i.attributes |= 0x1;
        return i;
    }

    // FILE_NETWORK_OPEN_INFORMATION (0x38 bytes)
    static void WriteNetworkOpenInfo(uint32_t out, const HostInfo& i)
    {
        w64(out + 0x00, i.creation);
        w64(out + 0x08, i.access);
        w64(out + 0x10, i.write);
        w64(out + 0x18, i.write);
        w64(out + 0x20, (i.size + 0xFFF) & ~0xFFFull);
        w64(out + 0x28, i.size);
        w32(out + 0x30, i.attributes);
        w32(out + 0x34, 0);
    }

    static fs::path PathFromObjectAttributes(uint32_t oa, std::string* guestOut)
    {
        std::string name = ReadObjectAttributesName(oa);
        uint32_t root = oa ? r32(oa) : 0;
        if (root)
        {
            if (auto dir = LookupHandleAs<FileObject>(root))
            {
                if (guestOut) *guestOut = dir->guestPath + "\\" + name;
                return name.empty() ? dir->hostPath : dir->hostPath / fs::path(name);
            }
        }
        if (guestOut) *guestOut = name;
        return ResolveGuestPath(name);
    }

    // Shared by NtCreateFile / NtOpenFile
    static uint32_t OpenFile(uint32_t handlePtr, uint32_t access, uint32_t oa, uint32_t iosb,
                             uint32_t disposition, uint32_t options)
    {
        std::string guest;
        fs::path p = PathFromObjectAttributes(oa, &guest);
        if (p.empty())
        {
            LOGW("OpenFile: unknown device in '%s'", guest.c_str());
            SetIosb(iosb, STATUS_OBJECT_PATH_NOT_FOUND, 0);
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }
        p = archive::Redirect(p); // translation and mods (archive_overlay.h)
        voices::FileOpened(p);

        HostInfo info = QueryHost(p);
        bool wantDir = (options & 0x1) != 0;    // FILE_DIRECTORY_FILE
        bool wantFile = (options & 0x40) != 0;  // FILE_NON_DIRECTORY_FILE
        constexpr uint32_t GENERIC_WRITE_ = 0x40000000, FILE_WRITE_DATA_ = 0x2, FILE_APPEND_DATA_ = 0x4;
        bool write = (access & (GENERIC_WRITE_ | FILE_WRITE_DATA_ | FILE_APPEND_DATA_)) != 0;

        uint32_t information = 1; // FILE_OPENED
        if (!info.exists)
        {
            // 0 SUPERSEDE, 1 OPEN, 2 CREATE, 3 OPEN_IF, 4 OVERWRITE, 5 OVERWRITE_IF
            if (disposition == 1 || disposition == 4)
            {
                LOGI("OpenFile: not found '%s'", guest.c_str());
                SetIosb(iosb, STATUS_OBJECT_NAME_NOT_FOUND, 5);
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }
            std::error_code ec;
            fs::create_directories(wantDir ? p : p.parent_path(), ec);
            information = 2; // FILE_CREATED
        }
        else if (disposition == 2)
        {
            SetIosb(iosb, STATUS_OBJECT_NAME_COLLISION, 4);
            return STATUS_OBJECT_NAME_COLLISION;
        }

        auto f = std::make_shared<FileObject>();
        f->hostPath = p;
        f->guestPath = guest;
        f->translated = archive::Classify(p);
        f->header = AllocSystem(0x20);
        InitDispatcherHeader(f->header, kNotificationEvent, 1);

        if (wantDir || (info.exists && info.dir))
        {
            if (wantFile && info.exists && info.dir)
            {
                SetIosb(iosb, STATUS_ACCESS_DENIED, 0);
                return 0xC00000BA; // STATUS_FILE_IS_A_DIRECTORY
            }
            f->isDirectory = true;
        }
        else
        {
            DWORD creation = OPEN_EXISTING;
            switch (disposition)
            {
            case 0: creation = CREATE_ALWAYS; information = info.exists ? 0 : 2; break;
            case 1: creation = OPEN_EXISTING; break;
            case 2: creation = CREATE_NEW; break;
            case 3: creation = OPEN_ALWAYS; break;
            case 4: creation = TRUNCATE_EXISTING; information = 3; break;
            case 5: creation = info.exists ? TRUNCATE_EXISTING : CREATE_NEW; information = info.exists ? 3 : 2; break;
            }
            bool needWrite = write || disposition != 1;
            // never write into the game directory
            if (needWrite && p.native().rfind(g_gameRoot.native(), 0) == 0)
            {
                if (disposition != 1 && disposition != 3)
                {
                    SetIosb(iosb, STATUS_ACCESS_DENIED, 0);
                    return STATUS_ACCESS_DENIED;
                }
                needWrite = false;
            }
            f->host = CreateFileW(p.c_str(), GENERIC_READ | (needWrite ? GENERIC_WRITE : 0),
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, creation,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f->host == INVALID_HANDLE_VALUE)
            {
                DWORD err = GetLastError();
                LOGW("OpenFile: CreateFileW('%s') failed (%lu)", guest.c_str(), err);
                uint32_t st = err == ERROR_FILE_NOT_FOUND ? STATUS_OBJECT_NAME_NOT_FOUND :
                              err == ERROR_PATH_NOT_FOUND ? STATUS_OBJECT_PATH_NOT_FOUND : STATUS_ACCESS_DENIED;
                SetIosb(iosb, st, 0);
                return st;
            }
        }

        uint32_t h = CreateHandle(f);
        w32(handlePtr, h);
        SetIosb(iosb, STATUS_SUCCESS, information);
        LOGI("OpenFile '%s' -> %08X%s", guest.c_str(), h, f->isDirectory ? " (dir)" : "");
        return STATUS_SUCCESS;
    }

    // Case-insensitive '*' / '?' wildcard match
    static bool PathMatchSpecExW_Compat(const wchar_t* name, const wchar_t* pat)
    {
        if (*pat == 0)
            return *name == 0;
        if (*pat == L'*')
            return PathMatchSpecExW_Compat(name, pat + 1) || (*name && PathMatchSpecExW_Compat(name + 1, pat));
        if (*name == 0)
            return false;
        if (*pat == L'?' || towlower(*pat) == towlower(*name))
            return PathMatchSpecExW_Compat(name + 1, pat + 1);
        return false;
    }

    static uint32_t StackArg(PPCContext& ctx, int index) // index >= 8
    {
        return r32(ctx.r1.u32 + 0x54 + (index - 8) * 8);
    }

    // Completes a (synchronously performed) I/O request: IO_STATUS_BLOCK, event, and the
    // optional completion APC (routine | 1 marks an XAPI I/O completion wrapper).
    static void CompleteIo(uint32_t event, uint32_t iosb, uint32_t status, uint32_t info,
                           uint32_t apcRoutine = 0, uint32_t apcContext = 0)
    {
        SetIosb(iosb, status, info);
        if (event)
            if (uint32_t h = HandleToHeader(event))
                SetEvent(h);
        if (apcRoutine)
            QueueApc(CurrentThread(), apcRoutine & ~1u, apcContext, iosb, 0);
    }
}

// NtCreateFile(handle*, access, obj_attrs, iosb*, allocation_size*, file_attributes, share_access, disposition, [options])
GUEST_IMPORT(NtCreateFile)
{
    ctx.r3.u64 = OpenFile(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r10.u32, StackArg(ctx, 8));
}

// NtOpenFile(handle*, access, obj_attrs, iosb*, share_access, open_options)
GUEST_IMPORT(NtOpenFile)
{
    ctx.r3.u64 = OpenFile(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, 1, ctx.r8.u32);
}

// NtReadFile(handle, event, apc_routine, apc_context, iosb*, buffer, length, byte_offset*)
GUEST_IMPORT(NtReadFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!f || f->host == INVALID_HANDLE_VALUE) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    uint32_t event = ctx.r4.u32, iosb = ctx.r7.u32, buffer = ctx.r8.u32, length = ctx.r9.u32, offPtr = ctx.r10.u32;
    uint64_t offset = offPtr ? r64(offPtr) : f->position;
    if (offPtr && offset == 0xFFFFFFFFFFFFFFFEull) offset = f->position; // FILE_USE_FILE_POINTER_POSITION

    DWORD read = 0;
    BOOL ok = ReadHost(*f, offset, buffer, length, read);
    HostWriteDone(buffer, read);
    if (!ok && GetLastError() != ERROR_HANDLE_EOF)
    {
        LOGW("NtReadFile(%s) failed: %lu", f->guestPath.c_str(), GetLastError());
        CompleteIo(event, iosb, STATUS_UNSUCCESSFUL, 0);
        ctx.r3.u64 = STATUS_UNSUCCESSFUL;
        return;
    }
    f->position = offset + read;
    uint32_t status = (read == 0 && length != 0) ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    CompleteIo(event, iosb, status, read, ctx.r5.u32, ctx.r6.u32);
    LOGT("NtReadFile(%s, off=0x%llX, len=0x%X, event=%08X, apc=%08X/%08X) -> 0x%X", f->guestPath.c_str(), offset, length,
         event, ctx.r5.u32, ctx.r6.u32, read);
    ctx.r3.u64 = status;
}

// NtReadFileScatter(handle, event, apc, apc_ctx, iosb*, segments*, length, byte_offset*)
GUEST_IMPORT(NtReadFileScatter)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!f || f->host == INVALID_HANDLE_VALUE) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    uint32_t event = ctx.r4.u32, iosb = ctx.r7.u32, segs = ctx.r8.u32, length = ctx.r9.u32, offPtr = ctx.r10.u32;
    uint64_t offset = offPtr ? r64(offPtr) : f->position;
    uint32_t total = 0;
    for (uint32_t i = 0; total < length; i++)
    {
        uint32_t page = uint32_t(r64(segs + i * 8));
        uint32_t chunk = std::min<uint32_t>(0x1000, length - total);
        DWORD read = 0;
        ReadHost(*f, offset + total, page, chunk, read);
        HostWriteDone(page, read);
        total += read;
        if (read < chunk)
            break;
    }
    f->position = offset + total;
    CompleteIo(event, iosb, STATUS_SUCCESS, total, ctx.r5.u32, ctx.r6.u32);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtWriteFile(handle, event, apc, apc_ctx, iosb*, buffer, length, byte_offset*)
GUEST_IMPORT(NtWriteFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!f || f->host == INVALID_HANDLE_VALUE) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    uint32_t event = ctx.r4.u32, iosb = ctx.r7.u32, buffer = ctx.r8.u32, length = ctx.r9.u32, offPtr = ctx.r10.u32;
    uint64_t offset = offPtr ? r64(offPtr) : f->position;
    if (offPtr && offset == 0xFFFFFFFFFFFFFFFEull) offset = f->position;
    OVERLAPPED ov{};
    ov.Offset = uint32_t(offset);
    ov.OffsetHigh = uint32_t(offset >> 32);
    DWORD written = 0;
    if (!WriteFile(f->host, g2h<void>(buffer), length, &written, &ov))
    {
        CompleteIo(event, iosb, STATUS_ACCESS_DENIED, 0);
        ctx.r3.u64 = STATUS_ACCESS_DENIED;
        return;
    }
    f->position = offset + written;
    CompleteIo(event, iosb, STATUS_SUCCESS, written, ctx.r5.u32, ctx.r6.u32);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtWriteFileGather(handle, event, apc, apc_ctx, iosb*, segments*, length, byte_offset*)
GUEST_IMPORT(NtWriteFileGather)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!f || f->host == INVALID_HANDLE_VALUE) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    uint32_t event = ctx.r4.u32, iosb = ctx.r7.u32, segs = ctx.r8.u32, length = ctx.r9.u32, offPtr = ctx.r10.u32;
    uint64_t offset = offPtr ? r64(offPtr) : f->position;
    uint32_t total = 0;
    for (uint32_t i = 0; total < length; i++)
    {
        uint32_t page = uint32_t(r64(segs + i * 8));
        uint32_t chunk = std::min<uint32_t>(0x1000, length - total);
        OVERLAPPED ov{};
        ov.Offset = uint32_t(offset + total);
        ov.OffsetHigh = uint32_t((offset + total) >> 32);
        DWORD written = 0;
        WriteFile(f->host, g2h<void>(page), chunk, &written, &ov);
        total += written;
        if (written < chunk)
            break;
    }
    f->position = offset + total;
    CompleteIo(event, iosb, STATUS_SUCCESS, total, ctx.r5.u32, ctx.r6.u32);
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(NtFlushBuffersFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (f && f->host != INVALID_HANDLE_VALUE) FlushFileBuffers(f->host);
    SetIosb(ctx.r4.u32, STATUS_SUCCESS, 0);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtQueryInformationFile(handle, iosb*, info*, length, class)
GUEST_IMPORT(NtQueryInformationFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!f) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    uint32_t iosb = ctx.r4.u32, out = ctx.r5.u32, len = ctx.r6.u32, cls = ctx.r7.u32;
    HostInfo i = QueryHost(f->hostPath);
    uint32_t written = 0;
    switch (cls)
    {
    case 4: // FileBasicInformation
        w64(out + 0, i.creation); w64(out + 8, i.access); w64(out + 16, i.write); w64(out + 24, i.write);
        w32(out + 32, i.attributes); w32(out + 36, 0);
        written = 40;
        break;
    case 5: // FileStandardInformation
        w64(out + 0, (i.size + 0xFFF) & ~0xFFFull); w64(out + 8, i.size);
        w32(out + 16, 1); w8(out + 20, 0); w8(out + 21, i.dir ? 1 : 0); w16(out + 22, 0);
        written = 24;
        break;
    case 6: // FileInternalInformation
        w64(out, std::hash<std::wstring>{}(f->hostPath.native()));
        written = 8;
        break;
    case 14: // FilePositionInformation
        w64(out, f->position);
        written = 8;
        break;
    case 17: // FileAlignmentInformation
        w32(out, 0);
        written = 4;
        break;
    case 20: // FileEndOfFileInformation
        w64(out, i.size);
        written = 8;
        break;
    case 34: // FileNetworkOpenInformation
        WriteNetworkOpenInfo(out, i);
        written = 0x38;
        break;
    default:
        LOGW("NtQueryInformationFile: unhandled class %u (len %u)", cls, len);
        SetIosb(iosb, STATUS_INVALID_PARAMETER, 0);
        ctx.r3.u64 = STATUS_INVALID_PARAMETER;
        return;
    }
    SetIosb(iosb, STATUS_SUCCESS, written);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtSetInformationFile(handle, iosb*, info*, length, class)
GUEST_IMPORT(NtSetInformationFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!f) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    uint32_t iosb = ctx.r4.u32, in = ctx.r5.u32, cls = ctx.r7.u32;
    switch (cls)
    {
    case 14: // FilePositionInformation
        f->position = r64(in);
        break;
    case 19: // FileAllocationInformation
    case 20: // FileEndOfFileInformation
    {
        LARGE_INTEGER li; li.QuadPart = int64_t(r64(in));
        if (f->host != INVALID_HANDLE_VALUE && cls == 20)
        {
            SetFilePointerEx(f->host, li, nullptr, FILE_BEGIN);
            SetEndOfFile(f->host);
        }
        break;
    }
    case 13: // FileDispositionInformation (delete on close)
        if (r8(in))
        {
            if (f->host != INVALID_HANDLE_VALUE) { ::CloseHandle(f->host); f->host = INVALID_HANDLE_VALUE; }
            std::error_code ec;
            fs::remove(f->hostPath, ec);
        }
        break;
    case 4: // FileBasicInformation - ignore timestamps
        break;
    default:
        LOGW("NtSetInformationFile: unhandled class %u", cls);
        break;
    }
    SetIosb(iosb, STATUS_SUCCESS, 0);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtQueryFullAttributesFile(obj_attrs, FILE_NETWORK_OPEN_INFORMATION*)
GUEST_IMPORT(NtQueryFullAttributesFile)
{
    std::string guest;
    fs::path p = PathFromObjectAttributes(ctx.r3.u32, &guest);
    HostInfo i = p.empty() ? HostInfo{} : QueryHost(p);
    if (!i.exists)
    {
        LOGT("NtQueryFullAttributesFile: not found '%s'", guest.c_str());
        ctx.r3.u64 = STATUS_OBJECT_NAME_NOT_FOUND;
        return;
    }
    WriteNetworkOpenInfo(ctx.r4.u32, i);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtQueryVolumeInformationFile(handle, iosb*, info*, length, class)
GUEST_IMPORT(NtQueryVolumeInformationFile)
{
    uint32_t iosb = ctx.r4.u32, out = ctx.r5.u32, len = ctx.r6.u32, cls = ctx.r7.u32;
    memset(g2h<void>(out), 0, len);
    uint32_t written = 0;
    switch (cls)
    {
    case 1: // FileFsVolumeInformation
        w64(out, 0); w32(out + 8, 0x12345678); w32(out + 12, 0); w8(out + 16, 0);
        written = 0x18;
        break;
    case 3: // FileFsSizeInformation
        w64(out, 0x100000); w64(out + 8, 0x80000); w32(out + 16, 1); w32(out + 20, 0x1000);
        written = 24;
        break;
    case 5: // FileFsAttributeInformation
    {
        const char name[] = "FATX";
        w32(out, 0x6); w32(out + 4, 255); w32(out + 8, 4);
        memcpy(g2h<char>(out + 12), name, 4);
        written = 16;
        break;
    }
    default:
        LOGW("NtQueryVolumeInformationFile: unhandled class %u", cls);
        break;
    }
    SetIosb(iosb, STATUS_SUCCESS, written);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtQueryDirectoryFile(handle, event, apc, apc_ctx, iosb*, info*, length, file_name(ANSI_STRING*), [restart_scan])
GUEST_IMPORT(NtQueryDirectoryFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!f || !f->isDirectory) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    uint32_t iosb = ctx.r7.u32, out = ctx.r8.u32, len = ctx.r9.u32;
    std::string pattern = ReadAnsiString(ctx.r10.u32);
    bool restart = StackArg(ctx, 8) != 0;

    if (!f->enumStarted || restart)
    {
        f->entries.clear();
        f->enumIndex = 0;
        f->enumStarted = true;
        std::error_code ec;
        std::wstring wpat(pattern.begin(), pattern.end());
        for (auto& e : fs::directory_iterator(f->hostPath, ec))
        {
            if (wpat.empty() || wpat == L"*" || wpat == L"*.*" ||
                PathMatchSpecExW_Compat(e.path().filename().c_str(), wpat.c_str()))
                f->entries.push_back(e);
        }
    }

    if (f->enumIndex >= f->entries.size())
    {
        SetIosb(iosb, STATUS_NO_MORE_FILES, 0);
        ctx.r3.u64 = STATUS_NO_MORE_FILES;
        return;
    }

    // One entry per call (FILE_DIRECTORY_INFORMATION, name at 0x40)
    auto& e = f->entries[f->enumIndex];
    std::string name = e.path().filename().string();
    uint32_t need = 0x40 + uint32_t(name.size());
    if (need > len)
    {
        SetIosb(iosb, STATUS_BUFFER_TOO_SMALL, 0);
        ctx.r3.u64 = STATUS_BUFFER_TOO_SMALL;
        return;
    }
    f->enumIndex++;
    HostInfo i = QueryHost(e.path());
    w32(out + 0x00, 0);
    w32(out + 0x04, 0);
    w64(out + 0x08, i.creation);
    w64(out + 0x10, i.access);
    w64(out + 0x18, i.write);
    w64(out + 0x20, i.write);
    w64(out + 0x28, i.size);
    w64(out + 0x30, (i.size + 0xFFF) & ~0xFFFull);
    w32(out + 0x38, i.attributes);
    w32(out + 0x3C, uint32_t(name.size()));
    memcpy(g2h<char>(out + 0x40), name.data(), name.size());
    SetIosb(iosb, STATUS_SUCCESS, need);
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(NtDeviceIoControlFile)
{
    LOGW("NtDeviceIoControlFile(handle=%08X, code=%08X) stubbed", ctx.r3.u32, ctx.r8.u32);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ObCreateSymbolicLink(ANSI_STRING* link, ANSI_STRING* target)
GUEST_IMPORT(ObCreateSymbolicLink)
{
    AddSymbolicLink(ReadAnsiString(ctx.r3.u32), ReadAnsiString(ctx.r4.u32));
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(ObDeleteSymbolicLink)
{
    ctx.r3.u64 = STATUS_SUCCESS;
}
