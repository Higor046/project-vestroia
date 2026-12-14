// Player-facing setup when Bakugan.exe is started directly: find the game files (or send the player
// to the Project Vestroia launcher / extract their own ISO as a fallback), check the default.xex
// version, and show readable error messages (PT-BR / English). The ISO extractor, SHA-256 and the
// language choice live in the shared VestroiaCommon library (common/).
#include "first_run.h"
#include "../runtime/common.h"
#include "vestroia.h"

#include <thread>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")

namespace fs = std::filesystem;
using vestroia::Portuguese;
using vestroia::T;
using vestroia::Widen;

namespace rt
{
    void LogFlush();
}

namespace app
{
    namespace
    {
        constexpr const wchar_t* kCaption = L"Project Vestroia - Bakugan: Battle Brawlers";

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

        // Runs the shared extractor on a worker thread while this thread drives a shell progress dialog.
        bool ExtractWithDialog(const fs::path& iso, const fs::path& root, std::string& error)
        {
            vestroia::ExtractProgress progress;
            bool ok = false;
            std::thread worker([&] { ok = vestroia::InstallFromIso(iso, root, &progress, error); });

            IProgressDialog* dialog = nullptr;
            HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (SUCCEEDED(CoCreateInstance(CLSID_ProgressDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
            {
                dialog->SetTitle(kCaption);
                dialog->SetLine(1, T(L"Extraindo os arquivos do jogo da sua ISO...", L"Extracting the game files from your ISO..."), FALSE, nullptr);
                dialog->StartProgressDialog(nullptr, nullptr, PROGDLG_NORMAL | PROGDLG_AUTOTIME, nullptr);
            }
            while (WaitForSingleObject(worker.native_handle(), 100) == WAIT_TIMEOUT)
            {
                if (!dialog)
                    continue;
                std::wstring current;
                {
                    std::lock_guard<std::mutex> lock(progress.mutex);
                    current = Widen(progress.current);
                }
                dialog->SetLine(2, current.c_str(), TRUE, nullptr);
                dialog->SetProgress64(progress.done.load(), std::max<uint64_t>(progress.total.load(), 1));
                if (dialog->HasUserCancelled())
                    progress.cancel = true;
            }
            worker.join();
            if (dialog)
            {
                dialog->StopProgressDialog();
                dialog->Release();
            }
            if (SUCCEEDED(com))
                CoUninitialize();
            return ok;
        }

        // Starts ProjectVestroia.exe (next to this exe) on its install page. False if it is missing.
        bool OpenLauncher(const fs::path& exeDir)
        {
            fs::path launcher = exeDir / "ProjectVestroia.exe";
            std::error_code ec;
            if (!fs::exists(launcher, ec))
                return false;
            std::wstring cmd = L"\"" + launcher.wstring() + L"\" --page install";
            STARTUPINFOW si = { sizeof(si) };
            PROCESS_INFORMATION pi = {};
            if (!CreateProcessW(launcher.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, exeDir.c_str(), &si, &pi))
                return false;
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return true;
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
        LOGI("First run: game files not found (target %s)", target.string().c_str());
        rt::LogFlush();

        // Normal path: the launcher has the installer (progress bar, version check).
        if (fs::exists(exeDir / "ProjectVestroia.exe", ec))
        {
            int answer = MessageBoxW(nullptr,
                T(L"Os arquivos do jogo ainda não foram instalados.\n\n"
                  L"Abra o Project Vestroia (ProjectVestroia.exe) e use \"Instalar jogo\" para extrair a SUA ISO "
                  L"de Bakugan: Battle Brawlers (Xbox 360, versão americana).\n\nAbrir o Project Vestroia agora?",
                  L"The game files are not installed yet.\n\n"
                  L"Open Project Vestroia (ProjectVestroia.exe) and use \"Install game\" to extract YOUR "
                  L"Bakugan: Battle Brawlers (Xbox 360, USA version) ISO.\n\nOpen Project Vestroia now?"),
                kCaption, MB_YESNO | MB_ICONINFORMATION | MB_SETFOREGROUND);
            if (answer == IDYES && OpenLauncher(exeDir))
                LOGI("First run: opened the launcher");
            return false;
        }

        // Fallback (no launcher next to the game): ask for the ISO here.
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
        while (true)
        {
            rt::LogFlush();
            int answer = MessageBoxW(nullptr, prompt.c_str(), kCaption, MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND);
            if (answer != IDOK)
            {
                LOGI("First run: cancelled by the player");
                return false;
            }
            fs::path iso;
            if (!PickIso(iso))
                continue;
            LOGI("First run: ISO %s", iso.string().c_str());
            std::string error;
            if (ExtractWithDialog(iso, exeDir, error))
            {
                LOGI("Game files extracted to %s", target.string().c_str());
                game = target;
                return true;
            }
            LOGE("ISO extraction failed: %s", error.c_str());
            if (error == "cancelled")
                continue;
            std::wstring message = std::wstring(T(L"Não foi possível extrair a ISO:\n\n", L"Could not extract the ISO:\n\n")) + Widen(error);
            MessageBoxW(nullptr, message.c_str(), kCaption, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        }
    }

    void CheckGameVersion(const fs::path& xex)
    {
        std::string hash = vestroia::Sha256File(xex);
        bool match = hash == vestroia::kExpectedXexSha256;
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
        std::wstring files = logFile.wstring() + (dumpFile.empty() ? L"" : L"\n" + dumpFile.wstring());
        std::wstring message = Portuguese()
            ? L"O jogo fechou por causa de um erro.\n\nPara ajudar a corrigir, abra o Project Vestroia e use \"Relatar problema\" "
              L"(ele junta o log e o dump num .zip), ou envie estes arquivos junto com o que você estava fazendo:\n\n" + files
            : L"The game closed because of an error.\n\nTo help fix it, open Project Vestroia and use \"Report a problem\" "
              L"(it packs the log and the dump into a .zip), or send these files along with what you were doing:\n\n" + files;
        MessageBoxW(nullptr, message.c_str(), kCaption, MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
    }

    bool ExtractIsoForTest(const fs::path& iso, const fs::path& out)
    {
        std::string error;
        bool ok = vestroia::ExtractIso(iso, out, nullptr, error);
        if (!ok)
            LOGE("ISO extraction failed: %s", error.c_str());
        return ok;
    }
}
