// RecompLauncher (https://recomplauncher.com) support, with the recomplauncher.json at the top of the repository
// (packed next to ProjectVestroia.exe in every release zip by .github/workflows/release.yml). The same program is the
// game and its setup step:
//   ProjectVestroia.exe --prepare [--game=<.iso or folder with default.xex>] [--install-tools]
//     no window; "progress <0..1> <text>" lines on stdout (UTF-8) for the launcher. Puts the player's copy in game\
//     (only when one is given), then builds Bakugan.exe from it, as "Recompilar o jogo" does but with no window.
//     Already current: "progress 1 Already built". A wrong copy: "wrong-input game <reason>" and exit 3.
//     --install-tools lets the build install what it needs with winget (the player ticked the Visual Studio licence).
//   ProjectVestroia.exe --play
//     starts Bakugan.exe without the launcher's window and waits for it (its exit code; kNotBuilt if there is none).
// Under RecompLauncher (RECOMPLAUNCHER=1) the launcher never updates itself: RecompLauncher installs each release.
#pragma once

namespace vestroia::recomp
{
    constexpr int kNotBuilt = 252;    // --play without Bakugan.exe (recomplauncher.json exit_codes)
    constexpr int kWrongCopy = 3;     // --prepare: the copy is not the USA game

    bool Active(); // started by RecompLauncher (RECOMPLAUNCHER=1)

    // --prepare / --play; false: not one of these. `code` = the process exit code.
    bool CommandLine(int argc, wchar_t** argv, int& code);
}
