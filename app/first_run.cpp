// Player-facing setup: find the game files or extract them from the player's own disc image (ISO,
// XDVDFS), check the default.xex version, and show readable error messages (PT-BR / English).
#include "first_run.h"
#include "../runtime/common.h"

#include <cstring>
#include <set>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <commdlg.h>
#include <shlobj.h>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")

namespace fs = std::filesystem;

namespace rt
{
    void LogFlush();
}

namespace app
{
    namespace
    {
        // SHA-256 of the default.xex this build was recompiled from (Bakugan: Battle Brawlers, USA).
        constexpr const char* kExpectedXexSha256 = "7F47FF62B744239FB3C1B98BB9CA26AB38B3D33CD148BBA6D14C03739F7AB29B";
        constexpr const wchar_t* kCaption = L"Bakugan: Battle Brawlers (recomp)";

        // Portuguese if the Windows display language or the regional format is Portuguese (many
        // Brazilian players run an English Windows with Brazilian formats).
        bool Portuguese()
        {
            return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE || PRIMARYLANGID(LANGIDFROMLCID(GetUserDefaultLCID())) == LANG_PORTUGUESE;
        }
        const wchar_t* T(const wchar_t* pt, const wchar_t* en) { return Portuguese() ? pt : en; }

        std::wstring Widen(const std::string& s)
        {
            int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
            std::wstring w(n, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
            return w;
        }

        // ---- XDVDFS (Xbox / Xbox 360 disc file system) ----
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

        // Extracts into `out` (created). Progress: IProgressDialog; returns false on error/cancel.
        bool ExtractImage(const fs::path& iso, const fs::path& out, std::string& error)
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
            ULARGE_INTEGER freeBytes = {};
            std::error_code ec;
            fs::create_directories(out, ec);
            if (GetDiskFreeSpaceExW(out.c_str(), &freeBytes, nullptr, nullptr) && freeBytes.QuadPart < total + (256ull << 20))
            {
                error = "not enough disk space (" + std::to_string(total >> 20) + " MB needed)";
                return false;
            }
            LOGI("Extracting %zu files (%llu MB) from %s (partition at %llX)", files.size(), (unsigned long long)(total >> 20),
                 iso.string().c_str(), (unsigned long long)image.partition);

            IProgressDialog* progress = nullptr;
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (SUCCEEDED(CoCreateInstance(CLSID_ProgressDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&progress))))
            {
                progress->SetTitle(kCaption);
                progress->SetLine(1, T(L"Extraindo os arquivos do jogo da sua ISO...", L"Extracting the game files from your ISO..."), FALSE, nullptr);
                progress->StartProgressDialog(nullptr, nullptr, PROGDLG_NORMAL | PROGDLG_AUTOTIME, nullptr);
            }
            for (const fs::path& d : dirs)
                fs::create_directories(out / d, ec);
            std::vector<uint8_t> buffer(4u << 20);
            uint64_t done = 0;
            bool ok = true;
            for (const FileEntry& f : files)
            {
                if (progress)
                    progress->SetLine(2, f.rel.wstring().c_str(), TRUE, nullptr);
                HANDLE h = CreateFileW((out / f.rel).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE)
                {
                    error = "cannot create " + f.rel.string();
                    ok = false;
                    break;
                }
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
                    done += n;
                    if (progress)
                    {
                        progress->SetProgress64(done, total);
                        if (progress->HasUserCancelled())
                        {
                            error = "cancelled";
                            ok = false;
                        }
                    }
                }
                CloseHandle(h);
                if (!ok)
                    break;
            }
            if (progress)
            {
                progress->StopProgressDialog();
                progress->Release();
            }
            CoUninitialize();
            return ok;
        }

        bool PickIso(fs::path& iso)
        {
            wchar_t file[MAX_PATH] = {};
            OPENFILENAMEW ofn = { sizeof(ofn) };
            ofn.lpstrFilter = Portuguese() ? L"Imagem de disco do Xbox 360 (*.iso)\0*.iso\0Todos os arquivos\0*.*\0"
                                           : L"Xbox 360 disc image (*.iso)\0*.iso\0All files\0*.*\0";
            ofn.lpstrFile = file;
            ofn.nMaxFile = MAX_PATH;
            ofn.lpstrTitle = T(L"Selecione a ISO de Bakugan: Battle Brawlers (Xbox 360)", L"Select your Bakugan: Battle Brawlers (Xbox 360) ISO");
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
            if (!GetOpenFileNameW(&ofn))
                return false;
            iso = file;
            return true;
        }

        std::string Sha256(const fs::path& path)
        {
            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return {};
            BCRYPT_ALG_HANDLE alg = nullptr;
            BCRYPT_HASH_HANDLE hash = nullptr;
            std::string hex;
            if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
                BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0)))
            {
                std::vector<uint8_t> buffer(1u << 20);
                DWORD got = 0;
                while (ReadFile(h, buffer.data(), DWORD(buffer.size()), &got, nullptr) && got)
                    BCryptHashData(hash, buffer.data(), got, 0);
                uint8_t digest[32];
                if (BCRYPT_SUCCESS(BCryptFinishHash(hash, digest, sizeof(digest), 0)))
                {
                    char b[3];
                    for (uint8_t v : digest)
                    {
                        snprintf(b, sizeof(b), "%02X", v);
                        hex += b;
                    }
                }
            }
            if (hash)
                BCryptDestroyHash(hash);
            if (alg)
                BCryptCloseAlgorithmProvider(alg, 0);
            CloseHandle(h);
            return hex;
        }
    }

    void ShowError(const wchar_t* pt, const wchar_t* en)
    {
        MessageBoxW(nullptr, T(pt, en), kCaption, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    }

    bool EnsureGameFiles(fs::path& game, const fs::path& exeDir)
    {
        std::error_code ec;
        if (fs::exists(game / "default.xex", ec))
            return true;
        fs::path target = exeDir / "game";
        std::wstring prompt = Portuguese()
            ? L"Os arquivos do jogo não foram encontrados.\n\n"
              L"Esta recomp usa a SUA cópia de Bakugan: Battle Brawlers (Xbox 360, versão americana). "
              L"Clique em OK e selecione o arquivo .iso do jogo: os arquivos (~3,2 GB) serão extraídos para:\n\n" +
                  target.wstring() +
                  L"\n\n(Ou extraia a ISO você mesmo para essa pasta - ela deve conter o default.xex.)"
            : L"The game files were not found.\n\n"
              L"This recomp uses YOUR copy of Bakugan: Battle Brawlers (Xbox 360, USA version). "
              L"Click OK and select the game's .iso file: its files (~3.2 GB) will be extracted to:\n\n" +
                  target.wstring() + L"\n\n(Or extract the ISO yourself into that folder - it must contain default.xex.)";
        LOGI("First run: game files not found, asking for the ISO (target %s)", target.string().c_str());
        while (true)
        {
            rt::LogFlush();
            ULONGLONG shown = GetTickCount64();
            int answer = MessageBoxW(nullptr, prompt.c_str(), kCaption, MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND);
            LOGI("First run: prompt answered %d after %llu ms", answer, GetTickCount64() - shown);
            rt::LogFlush();
            if (answer != IDOK)
            {
                LOGI("First run: cancelled by the player");
                return false;
            }
            fs::path iso;
            if (!PickIso(iso))
                continue;
            LOGI("First run: ISO %s", iso.string().c_str());
            fs::path partial = exeDir / "game.partial";
            fs::remove_all(partial, ec);
            std::string error;
            if (ExtractImage(iso, partial, error))
            {
                fs::remove_all(target, ec);
                fs::rename(partial, target, ec);
                if (!ec && fs::exists(target / "default.xex", ec))
                {
                    LOGI("Game files extracted to %s", target.string().c_str());
                    game = target;
                    return true;
                }
                error = "cannot rename game.partial to game: " + ec.message();
            }
            fs::remove_all(partial, ec);
            LOGE("ISO extraction failed: %s", error.c_str());
            if (error == "cancelled")
                continue;
            std::wstring message = std::wstring(T(L"Não foi possível extrair a ISO:\n\n", L"Could not extract the ISO:\n\n")) + Widen(error);
            MessageBoxW(nullptr, message.c_str(), kCaption, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        }
    }

    void CheckGameVersion(const fs::path& xex)
    {
        std::string hash = Sha256(xex);
        bool match = hash == kExpectedXexSha256;
        LOGI("default.xex SHA-256 %s (%s)", hash.c_str(), match ? "expected version" : "UNKNOWN VERSION");
        if (match || hash.empty())
            return;
        int answer = MessageBoxW(nullptr,
            T(L"O default.xex desta pasta não é a versão para a qual esta recomp foi feita "
              L"(Bakugan: Battle Brawlers, Xbox 360, EUA). O jogo provavelmente vai travar ou se comportar errado.\n\n"
              L"Continuar mesmo assim?",
              L"This folder's default.xex is not the version this recomp was built for "
              L"(Bakugan: Battle Brawlers, Xbox 360, USA). The game will likely crash or misbehave.\n\nContinue anyway?"),
            kCaption, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND);
        if (answer != IDYES)
            ExitProcess(2);
    }

    void ReportCrash(const fs::path& logFile, const fs::path& dumpFile)
    {
        std::wstring message = Portuguese()
            ? L"O jogo fechou por causa de um erro.\n\nPara ajudar a corrigir, envie estes arquivos junto com o que você estava fazendo:\n\n" +
                  logFile.wstring() + (dumpFile.empty() ? L"" : L"\n" + dumpFile.wstring())
            : L"The game closed because of an error.\n\nTo help fix it, send these files along with what you were doing:\n\n" +
                  logFile.wstring() + (dumpFile.empty() ? L"" : L"\n" + dumpFile.wstring());
        MessageBoxW(nullptr, message.c_str(), kCaption, MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
    }

    bool ExtractIsoForTest(const fs::path& iso, const fs::path& out)
    {
        std::string error;
        bool ok = ExtractImage(iso, out, error);
        if (!ok)
            LOGE("ISO extraction failed: %s", error.c_str());
        return ok;
    }
}
