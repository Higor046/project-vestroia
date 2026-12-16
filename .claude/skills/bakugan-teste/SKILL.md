---
name: bakugan-teste
description: Build, launch and test the Bakugan X360 recomp in one command - ready-made input routes (title, main menu, name screen, story to the 1st battle, Battle Arena practice/real match per arena, free play), screenshots + contact sheet, save backup/restore and a bakugan.log summary. Use when the user asks to test, run, open or play the game, check a fix in-game, reach a specific screen, or analyse what happened in a run (crash, freeze, audio, graphics).
---

# /bakugan-teste

Everything runs from `E:\BAKUGAN` with PowerShell. The user writes Portuguese: reply in Portuguese.

## 1. Pick the run

`tools\scripts\test\bakugan-test.ps1 -Route <route> [options]` (PowerShell tool, timeout ≥ duration + 60 s;
runs longer than ~8 min: `run_in_background`).

| Route | What it does | Time |
|---|---|---|
| `title` | boot with no input: logos + opening video | 75 s |
| `menu` | to the main menu, then **hands the pad to the user**, game stays open | ~85 s |
| `name` | main menu → STORY → name entry screen, pad handed back, game open (needs a save with a profile) | ~90 s |
| `story` | story mode to the 1st battle, name "Teste" typed automatically | 260 s |
| `arena` | Battle Arena Practice on `-Arena r1..r6` (r1 Aquos, r2 Subterra, r3 Ventus, r4 Darkus, r5 Pyrus, r6 Haos) | ~116 s |
| `battle` | real match vs CPU on `-Arena`, throw cycles (↓, A, A, RT 1.5 s every 7 s); a full match ≈ 10-15 min | 900 s |
| `play` | plain launch for the user, nothing scripted | - |

Options: `-Build` (runs `build.cmd` first; the game must be closed), `-Renderer xenia` (Xenia GPU module for
comparison; native is the default. The normal build has no Xenia: it runs `build_xenia\Bakugan.exe`, built
with `build_xenia.cmd`; `-Build` does not rebuild that one), `-Duration s`, `-ShotEvery s` (≥ 1), `-Tag text`,
`-RestoreSave <name>` / `-ClearSave` (both back up the current save first), `-NoBackup`,
`-Full` (shots at full window size instead of half, to compare image quality: FSR vs bilinear, AA...),
`-Env @{ VAR = "value" }` (extra environment variables, e.g. `BAKUGAN_TEST_FRAME_DELAY_MS = "45"` simulates
~21 fps; `BAKUGAN_AUDIO_FOLLOW_VIDEO = "0"` turns off audio following the frame rate).
`name`, `story`, `battle`, `play` back up the save automatically (`userdata_backup\savegame_<timestamp>.txt`).

The script refuses to start while `build\Bakugan.exe` is running. If the user may be playing, ask before
closing it; check `bakugan.log` first (e.g. `XamShowKeyboardUI` lines) so nothing they did is lost unnoticed.

## 2. Read the result

Output folder: `test_runs\<route>[_<arena>]_<timestamp>\` with `s<second>.png`, `sheet.png`, `bakugan.log`,
`summary.txt` (also printed). Look at `sheet.png` first (one image), then single shots only where needed.

Summary lines that matter:
- `GAME EXITED at N s` without `window closed by user` → real crash: check
  `%LOCALAPPDATA%\CrashDumps` and Application event log (WER), then the last log lines.
- `errors [E]` > 0 → read those lines.
- `underrun lines` > 0 or no audio level → audio problem (see docs\PIPELINE.md, Áudio).
- stub/unimplemented imports that are new → candidates for the bug.

## 3. Other pieces (call directly when needed)

- `tools\scripts\save.ps1 backup|restore [name]|clear|list` — save at `userdata\content\00000001\bakugan-title\savegame.txt`; base save of the user: `restore 2026-11-13` (the user's own profile).
- `tools\scripts\test\log_summary.ps1 [-Log path]` — summary of any log (default: last run, `bakugan.log`).
- Every game run writes `logs\bakugan_<date>_<time>.log` (newest 30 kept); `bakugan.log` is a hard link to the
  newest. When the user reports a problem from an earlier session, find it there by date/time.
- `tools\scripts\test\run_shots.ps1 -Script "<t>:<buttons>[/LT/RT/LX/LY/RX/RY],..." -OutDir … [-Release] [-KeepOpen] [-Env @{…}]` — custom routes.
  Buttons (hex): A 1000, B 2000, X 4000, Y 8000, START 0010, BACK 0020, ↑ 0001, ↓ 0002, ← 0004, → 0008,
  LB 0100, RB 0200. Times are seconds from process start; the pad holds the last value.
- `tools\scripts\test\sheet.ps1 -Dirs … -Out x.png` — contact sheet of several runs side by side (e.g. native vs xenia).
- Regenerate recompiled code after editing `config\bakugan.toml`:
  `tools\XenonRecomp\build\XenonRecomp\XenonRecomp.exe config\bakugan.toml tools\XenonRecomp\XenonUtils\ppc_context.h`, then `-Build` (~5 min).

## 4. Notes

- Timings are for the native renderer on this PC; if a route lands on the wrong screen, compare the shots
  with the route's step times (in the script) and adjust there, not ad hoc.
- With no save at all, the first boot creates one ("Saving game...") and the slot shows EMPTY; `name` then
  stops at the main menu — run `menu`/`name` again (the second boot has the profile).
- Record findings and fixed bugs in `docs\PIPELINE.md` (checklist "Para ficar estável"); renderer details in `docs\D3D_MAP.md`.
