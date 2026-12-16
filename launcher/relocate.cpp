// Install folder on another disk (see relocate.h).
#include "relocate.h"
#include "vestroia.h"

#include <algorithm>
#include <fstream>
#include <functional>
#include <thread>

#include <windows.h>
#include <shobjidl.h>
#include <wrl/client.h>

namespace vestroia::relocate
{
    namespace
    {
        constexpr const wchar_t* kFolderName = L"ProjectVestroia";
        constexpr const wchar_t* kExeName = L"ProjectVestroia.exe";
        constexpr const wchar_t* kStaging = L".vestroia-copia";
        // Player data: next to game\ (FindGameRoot). The rest is next to the launcher.
        constexpr const wchar_t* kRootItems[] = { L"game", L"userdata", L"logs" };
        constexpr const wchar_t* kExeItems[] = { L"cache", L"shaders_pc", L"source", L"Bakugan.exe", L"Bakugan.pdb", L"game_build.txt", L"VERSION.txt", L"settings.ini" };

        fs::path SelfPath()
        {
            wchar_t buf[32768];
            DWORD n = GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf)));
            return fs::path(std::wstring(buf, n));
        }

        // Source files nest deeply: paths past MAX_PATH need the \\?\ form.
        fs::path Long(const fs::path& p)
        {
            std::wstring s = fs::absolute(p).make_preferred().wstring();
            return s.rfind(L"\\\\", 0) == 0 ? fs::path(s) : fs::path(L"\\\\?\\" + s);
        }

        std::string Message(DWORD code)
        {
            wchar_t* text = nullptr;
            DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                                     reinterpret_cast<wchar_t*>(&text), 0, nullptr);
            std::wstring s(text ? text : L"", n);
            LocalFree(text);
            while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' '))
                s.pop_back();
            return Narrow(s) + " (" + std::to_string(code) + ")";
        }

        std::wstring Key(const fs::path& p)
        {
            std::error_code ec;
            fs::path full = fs::weakly_canonical(p, ec);
            std::wstring s = (ec ? fs::absolute(p, ec) : full).make_preferred().wstring();
            CharLowerBuffW(s.data(), DWORD(s.size()));
            while (s.size() > 3 && s.back() == L'\\')
                s.pop_back();
            return s;
        }

        bool Inside(const fs::path& child, const fs::path& parent)
        {
            std::wstring c = Key(child), p = Key(parent);
            return c == p || c.rfind(p + L"\\", 0) == 0;
        }

        // Junction or symbolic link (OneDrive placeholders are reparse points too, but real files).
        bool IsLink(const fs::path& p)
        {
            WIN32_FIND_DATAW d;
            HANDLE h = FindFirstFileW(p.c_str(), &d);
            if (h == INVALID_HANDLE_VALUE)
                return false;
            FindClose(h);
            return (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                   (d.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT || d.dwReserved0 == IO_REPARSE_TAG_SYMLINK);
        }

        // Build folders inside source\: CMake and Ninja keep absolute paths in them.
        bool SkippedInSource(const std::wstring& relative)
        {
            for (const wchar_t* s : { L"build", L"build_xenia", L"tools\\XenonRecomp\\build", L"tools\\XenosRecomp\\build", L"tools\\xexdump\\build" })
                if (_wcsicmp(relative.c_str(), s) == 0)
                    return true;
            return false;
        }

        struct Entry
        {
            fs::path from, to; // to: relative to the destination
            bool folder = false;
            uint64_t size = 0;
        };

        // Everything below `from`, links skipped (the item itself may be one: a game\ kept elsewhere).
        bool List(const fs::path& from, const fs::path& to, bool source, std::vector<Entry>& out, std::string& error)
        {
            std::error_code ec;
            if (!fs::is_directory(from, ec))
            {
                uint64_t size = fs::file_size(from, ec);
                if (ec)
                {
                    error = Narrow(from.wstring()) + ": " + Message(DWORD(ec.value()));
                    return false;
                }
                out.push_back({ from, to, false, size });
                return true;
            }
            out.push_back({ from, to, true, 0 });
            std::function<bool(const fs::path&, const fs::path&, const std::wstring&)> walk = [&](const fs::path& dir, const fs::path& rel, const std::wstring& inner) {
                for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
                {
                    const fs::path& p = it->path();
                    std::wstring sub = inner.empty() ? p.filename().wstring() : inner + L"\\" + p.filename().wstring();
                    if (IsLink(p) || (source && SkippedInSource(sub)))
                        continue;
                    std::error_code fe;
                    if (it->is_directory(fe))
                    {
                        out.push_back({ p, rel / p.filename(), true, 0 });
                        if (!walk(p, rel / p.filename(), sub))
                            return false;
                    }
                    else
                        out.push_back({ p, rel / p.filename(), false, it->file_size(fe) });
                }
                if (ec)
                    error = Narrow(dir.wstring()) + ": " + Message(DWORD(ec.value()));
                return !ec;
            };
            return walk(from, to, L"");
        }

        DWORD CALLBACK OnCopy(LARGE_INTEGER, LARGE_INTEGER transferred, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID data)
        {
            Progress& job = Job();
            uint64_t& last = *static_cast<uint64_t*>(data);
            job.done += uint64_t(transferred.QuadPart) - last;
            last = uint64_t(transferred.QuadPart);
            return job.cancel ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
        }

        bool CopyAll(const fs::path& root, const fs::path& folder, std::string& error)
        {
            Progress& job = Job();
            std::error_code ec;
            fs::path staging = Long(folder / kStaging), target = Long(folder), here = Long(ExeDir()), data = Long(root);
            fs::remove_all(staging, ec);

            std::vector<Entry> files;
            std::vector<fs::path> items; // top-level names, in the order they are put in place
            auto add = [&](const fs::path& from, const wchar_t* name) {
                if (!fs::exists(from, ec))
                    return true;
                items.push_back(name);
                return List(from, name, _wcsicmp(name, L"source") == 0, files, error);
            };
            for (const wchar_t* name : kExeItems)
                if (!add(here / name, name))
                    return false;
            for (fs::directory_iterator it(here, ec), end; !ec && it != end; it.increment(ec))
            {
                // The game's own DLLs only: the launcher's folder may be Downloads.
                std::wstring n = it->path().filename().wstring();
                CharLowerBuffW(n.data(), DWORD(n.size()));
                bool ours = n == L"dxcompiler.dll" || n == L"dxil.dll" || n.rfind(L"avcodec-", 0) == 0 || n.rfind(L"avutil-", 0) == 0 || n.rfind(L"swresample-", 0) == 0;
                if (ours && it->path().extension() == L".dll" && !add(it->path(), it->path().filename().c_str()))
                    return false;
            }
            for (const wchar_t* name : kRootItems)
                if (!add(data / name, name))
                    return false;
            items.push_back(kExeName);
            if (!List(Long(SelfPath()), kExeName, false, files, error))
                return false;

            uint64_t total = 0;
            for (const Entry& f : files)
                total += f.size;
            job.total = total;
            if (VolumeOf(folder).freeBytes < total + (512ull << 20))
            {
                error = std::string(T("falta espaço no disco de destino: são necessários ", "not enough space on the target disk: it takes ")) +
                        std::to_string((total >> 30) + 1) + " GB";
                return false;
            }

            fs::create_directories(staging, ec);
            SetFileAttributesW(staging.c_str(), FILE_ATTRIBUTE_HIDDEN);
            for (const Entry& f : files)
            {
                if (job.cancel)
                {
                    error = "cancelled";
                    return false;
                }
                if (f.folder)
                {
                    fs::create_directories(staging / f.to, ec);
                    if (ec)
                    {
                        error = Narrow(f.to.wstring()) + ": " + Message(DWORD(ec.value()));
                        return false;
                    }
                    continue;
                }
                {
                    std::lock_guard lock(job.mutex);
                    job.current = Narrow(f.to.wstring());
                }
                uint64_t last = 0;
                if (!CopyFileExW(f.from.c_str(), (staging / f.to).c_str(), OnCopy, &last, nullptr, 0))
                {
                    DWORD code = GetLastError();
                    error = job.cancel ? "cancelled" : Narrow(f.to.wstring()) + ": " + Message(code);
                    return false;
                }
                job.done += f.size - std::min(last, f.size);
            }

            // In place, undone if one fails. Only settings.ini and the launcher may exist already (Prepare).
            std::vector<fs::path> placed;
            for (const fs::path& item : items)
                if (!MoveFileExW((staging / item).c_str(), (target / item).c_str(), MOVEFILE_REPLACE_EXISTING))
                {
                    error = Narrow(item.wstring()) + ": " + Message(GetLastError());
                    for (const fs::path& p : placed)
                        MoveFileExW((target / p).c_str(), (staging / p).c_str(), MOVEFILE_REPLACE_EXISTING);
                    return false;
                }
                else
                    placed.push_back(item);
            return true;
        }

        // [launcher] moved_to, hex-encoded: the .ini functions would lose characters outside the ANSI code page.
        void WriteMovedTo(const fs::path& ini, const fs::path& folder)
        {
            std::wstring s = folder.wstring();
            if (s.empty())
                WritePrivateProfileStringW(L"launcher", L"moved_to", nullptr, ini.c_str());
            else if (s.size() < MAX_PATH)
            {
                wchar_t data[MAX_PATH] = {};
                std::copy(s.begin(), s.end(), data);
                WritePrivateProfileStructW(L"launcher", L"moved_to", data, sizeof(data), ini.c_str());
            }
        }

        fs::path ReadMovedTo(const fs::path& ini)
        {
            wchar_t data[MAX_PATH] = {};
            if (!GetPrivateProfileStructW(L"launcher", L"moved_to", data, sizeof(data), ini.c_str()))
                return {};
            data[MAX_PATH - 1] = 0;
            return data;
        }

        bool Launch(const fs::path& folder, const std::wstring& args)
        {
            fs::path exe = folder / kExeName;
            std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
            STARTUPINFOW si = { sizeof(si) };
            PROCESS_INFORMATION pi = {};
            if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, folder.c_str(), &si, &pi))
                return false;
            AllowSetForegroundWindow(pi.dwProcessId);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return true;
        }
    }

    Progress& Job()
    {
        static Progress job;
        return job;
    }

    Volume VolumeOf(const fs::path& path)
    {
        Volume v;
        std::error_code ec;
        v.root = fs::absolute(path, ec).root_path();
        wchar_t label[MAX_PATH + 1] = {}, type[MAX_PATH + 1] = {};
        if (GetVolumeInformationW(v.root.c_str(), label, MAX_PATH + 1, nullptr, nullptr, nullptr, type, MAX_PATH + 1))
        {
            v.label = Narrow(label);
            v.fileSystem = Narrow(type);
        }
        ULARGE_INTEGER free = {};
        if (GetDiskFreeSpaceExW(v.root.c_str(), &free, nullptr, nullptr))
            v.freeBytes = free.QuadPart;
        UINT kind = GetDriveTypeW(v.root.c_str());
        v.usable = (v.fileSystem == "NTFS" || v.fileSystem == "ReFS") && (kind == DRIVE_FIXED || kind == DRIVE_REMOVABLE);
        return v;
    }

    std::vector<Volume> Volumes()
    {
        // An empty card reader must not open a "no disk" box.
        DWORD old = 0;
        SetThreadErrorMode(SEM_FAILCRITICALERRORS, &old);
        std::vector<Volume> out;
        DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; i++)
        {
            if (!(mask & (1u << i)))
                continue;
            std::wstring root = { wchar_t(L'A' + i), L':', L'\\' };
            UINT kind = GetDriveTypeW(root.c_str());
            if (kind != DRIVE_FIXED && kind != DRIVE_REMOVABLE)
                continue;
            Volume v = VolumeOf(root);
            if (!v.fileSystem.empty())
                out.push_back(v);
        }
        SetThreadErrorMode(old, nullptr);
        return out;
    }

    bool PickFolder(HWND__* owner, fs::path& folder)
    {
        Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
        Microsoft::WRL::ComPtr<IShellItem> item;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
            return false;
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        dialog->SetTitle(T(L"Escolha onde instalar o Project Vestroia", L"Choose where to install Project Vestroia"));
        PWSTR path = nullptr;
        if (FAILED(dialog->Show(owner)) || FAILED(dialog->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
            return false;
        folder = path;
        CoTaskMemFree(path);
        std::error_code ec;
        if (!HasInstall(folder) && !SameFolder(folder, ExeDir()) && !fs::is_empty(folder, ec))
            folder /= kFolderName;
        return true;
    }

    bool HasInstall(const fs::path& folder)
    {
        std::error_code ec;
        for (const wchar_t* name : { L"game\\default.xex", L"userdata\\content", L"source\\tools\\scripts\\setup.ps1", L"Bakugan.exe" })
            if (fs::exists(folder / name, ec))
                return true;
        return false;
    }

    bool SameFolder(const fs::path& a, const fs::path& b) { return Key(a) == Key(b); }

    bool Prepare(const fs::path& folder, uint64_t needBytes, std::string& error)
    {
        Volume v = VolumeOf(folder);
        if (!v.usable)
        {
            error = T("esse disco não serve: ele precisa ser um disco deste PC em NTFS", "that disk cannot be used: it must be a disk of this PC in NTFS");
            return false;
        }
        if (folder.wstring().size() > 120)
        {
            error = T("o caminho da pasta é longo demais", "the folder path is too long");
            return false;
        }
        for (const wchar_t* name : { L"game", L"userdata", L"logs", L"cache", L"shaders_pc", L"source" })
            if (Inside(folder, ExeDir() / name))
            {
                error = T("essa pasta fica dentro da instalação atual", "that folder is inside the current install");
                return false;
            }
        if (v.freeBytes < needBytes)
        {
            error = std::string(T("falta espaço: são necessários ", "not enough space: it takes ")) + std::to_string(needBytes >> 30) + " GB";
            return false;
        }
        std::error_code ec;
        bool existed = fs::exists(folder, ec);
        fs::create_directories(folder, ec);
        if (ec)
        {
            error = std::string(T("não foi possível criar a pasta: ", "the folder could not be created: ")) + Message(DWORD(ec.value()));
            return false;
        }
        fs::path probe = folder / L".vestroia-teste";
        HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            DWORD code = GetLastError();
            if (!existed)
                fs::remove(folder, ec); // only if empty
            error = std::string(T("sem permissão para gravar nessa pasta: ", "cannot write to that folder: ")) + Message(code);
            return false;
        }
        CloseHandle(h);
        return true;
    }

    bool CopyLauncher(const fs::path& folder, std::string& error)
    {
        std::error_code ec;
        fs::path exe = folder / kExeName, ini = folder / L"settings.ini";
        // An install that is already there keeps its own launcher (it updates itself) and options.
        if (!(HasInstall(folder) && fs::exists(exe, ec)) && !CopyFileW(SelfPath().c_str(), exe.c_str(), FALSE))
        {
            error = Message(GetLastError());
            return false;
        }
        if (!fs::exists(ini, ec) && fs::exists(SettingsPath(), ec) && !CopyFileW(SettingsPath().c_str(), ini.c_str(), TRUE))
        {
            error = Message(GetLastError());
            return false;
        }
        return true;
    }

    void CopyAsync(const fs::path& root, const fs::path& folder)
    {
        Progress& job = Job();
        if (job.state == 1)
            return;
        job.cancel = false;
        job.done = job.total = 0;
        {
            std::lock_guard lock(job.mutex);
            job.current.clear();
            job.error.clear();
        }
        job.target = folder;
        job.state = 1;
        std::thread([root, folder] {
            Progress& job = Job();
            std::string error;
            bool ok = CopyAll(root, folder, error);
            std::error_code ec;
            fs::remove_all(Long(folder / kStaging), ec);
            {
                std::lock_guard lock(job.mutex);
                job.error = error;
            }
            job.state = ok ? 2 : 3;
        }).detach();
    }

    bool StartAt(const fs::path& folder, const std::wstring& args, std::string& error)
    {
        // The other way first: a folder the game once moved away from would send the launcher back here.
        WriteMovedTo(folder / L"settings.ini", {});
        if (!Launch(folder, L"--wait-pid " + std::to_wstring(GetCurrentProcessId()) + L" " + args))
        {
            error = Message(GetLastError());
            return false;
        }
        WriteMovedTo(SettingsPath(), folder);
        return true;
    }

    bool ForwardToMoved()
    {
        std::error_code ec;
        fs::path here = ExeDir(), at = here;
        for (int hop = 0; hop < 8; hop++)
        {
            fs::path next = ReadMovedTo(at / L"settings.ini");
            if (next.empty() || !fs::exists(next / kExeName, ec) || SameFolder(next, here))
                break;
            at = next;
        }
        return !SameFolder(at, here) && Launch(at, L"");
    }
}
