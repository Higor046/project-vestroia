# One-command test runs for the Bakugan recomp: optional build, save backup/restore, launch with a
# ready-made input route, screenshots, contact sheet and log summary.
#
#   bakugan-test.ps1 -Route <route> [-Arena r1..r6] [-Renderer xenia] [-Duration s] [-ShotEvery s]
#                    [-Build] [-RestoreSave <name>|-ClearSave] [-NoBackup] [-Tag text]
#
# Routes (timings measured on the native renderer; -Renderer xenia shifts the menu steps +6 s):
#   title   boot only, no input (logos + opening video)
#   menu    to the main menu (STORY selected), then the pad goes back to the user; game stays open
#   name    main menu -> STORY -> name entry screen; pad handed back; game stays open (needs a save
#           with a profile; with no save the first boot stops at the main menu instead)
#   story   story mode from the start to the 1st battle (~238 s), name "Teste" typed automatically
#   arena   Battle Arena on -Arena (r1..r4 first row, r5/r6 second): Practice with throw tutorial
#   battle  Battle Arena real match vs CPU on -Arena with throw cycles (A, A, hold RT) - long
#   play    plain launch for the user (no script, no shots)
# Output: test_runs\<route>[_<arena>]_<timestamp>\ with s*.png, sheet.png, bakugan.log, summary.txt
param(
    [Parameter(Mandatory)][ValidateSet("title", "menu", "name", "story", "arena", "battle", "play")][string]$Route,
    [ValidatePattern('^r[1-6]$')][string]$Arena = "r5",
    [ValidateSet("", "native", "xenia")][string]$Renderer = "",
    [int]$Duration = 0,
    [double]$ShotEvery = 0,
    [double]$ShotFrom = -1,
    [switch]$Build,
    [string]$RestoreSave = "",
    [switch]$ClearSave,
    [switch]$NoBackup,
    [string]$Tag = "",
    [string]$User = "",          # data folder with a copy of the save (default: userdata, the player's own save)
    [switch]$Full,               # full-size shots (default: half size), e.g. to compare image quality
    [hashtable]$Env = @{}        # extra environment variables for the game (e.g. @{ BAKUGAN_TEST_FRAME_DELAY_MS = "12" })
)
$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
$root = (Resolve-Path (Join-Path $here "..\..\..")).Path
$save = Join-Path $root "tools\scripts\save.ps1"

$running = Get-Process | Where-Object { $_.Path -eq (Join-Path $root "build\Bakugan.exe") }
if ($running) { throw "Bakugan.exe is already running (pid $($running.Id -join ', ')); close it first." }

if ($Build) {
    # stderr is merged inside cmd (CMake/clang warnings on stderr must not stop the script).
    & cmd /c "`"$root\build.cmd`" 2>&1" | Select-String -Pattern "error:|FAILED|Linking" | ForEach-Object { $_.Line }
    if ($LASTEXITCODE) { throw "build failed" }
}
if ($RestoreSave) { & $save restore $RestoreSave }
elseif ($ClearSave) { & $save clear }
elseif (-not $NoBackup -and -not $User -and $Route -in @("name", "story", "battle", "play")) { & $save backup }

$b = if ($Renderer -eq "xenia") { 10 } else { 4 } # menu shift (Xenia boots slower)
function Tap([double]$t, [string]$buttons) { ",$($t):$buttons,$($t + 0.3):0" }
function ArenaMoves([string]$a, [double]$t) {
    $n = [int]$a.Substring(1); $s = ""
    $moves = @()
    if ($n -le 4) { for ($i = 0; $i -lt 5 - $n; $i++) { $moves += "0004" } }
    else { for ($i = 0; $i -lt 4; $i++) { $moves += "0004" }; $moves += "0002"; if ($n -eq 6) { $moves += "0008" } }
    foreach ($m in $moves) { $s += Tap $t $m; $t += 1 }
    return @($s, $t)
}
# Title -> Battle Arena -> field select (START 45/48/52+b, A 57+b, Down 64+b, A 66+b/70+b).
function BattleArenaPrefix() { "45:0010,45.3:0" + (Tap 48 "0010") + (Tap (52 + $b) "0010") + (Tap (57 + $b) "1000") + (Tap (64 + $b) "0002") + (Tap (66 + $b) "1000") + (Tap (70 + $b) "1000") }

$script = ""; $envs = @{}; $release = $false; $keepOpen = $false
$dur = 0; $from = 20; $every = 5
switch ($Route) {
    "title" { $dur = 75; $from = 15; $every = 5 }
    "menu" {
        $script = "45:0010,45.3:0" + (Tap 48 "0010") + (Tap (52 + $b) "0010") + (Tap (60 + $b) "1000")
        $release = $true; $keepOpen = $true; $dur = 80 + $b; $from = 70 + $b; $every = 5
    }
    "name" {
        $script = "45:0010,45.3:0" + (Tap 48 "0010") + (Tap (52 + $b) "0010") + (Tap (60 + $b) "1000") + ",$(76 + $b):1000,$(76.2 + $b):0"
        $release = $true; $keepOpen = $true; $dur = 86 + $b; $from = 84 + $b; $every = 5
    }
    "story" {
        $script = "45:0010,45.3:0" + (Tap 48 "0010") + (Tap 52 "0010") + (Tap 57 "1000") + (Tap 64 "1000")
        for ($u = 67; $u -le 250; $u += 3) { $script += Tap $u "1000" }
        $envs = @{ BAKUGAN_PLAYER_NAME = "Teste"; BAKUGAN_PROMPT_AUTO = "500" }
        $dur = 260; $from = 60; $every = 10
    }
    "arena" {
        $script = BattleArenaPrefix
        $r = ArenaMoves $Arena (74 + $b); $script += $r[0]; $t = $r[1] + 1.5
        $script += Tap $t "1000"
        for ($u = $t + 3; $u -le 100 + $b; $u += 3) { $script += Tap $u "1000" }
        $dur = 112 + $b; $from = $t - 0.5; $every = 5
    }
    "battle" {
        $script = BattleArenaPrefix
        $r = ArenaMoves $Arena (74 + $b); $script += $r[0]; $t = $r[1] + 1.5
        $script += Tap $t "1000"
        for ($u = $t + 3; $u -lt 100 + $b; $u += 3) { $script += Tap $u "1000" }
        $dur = if ($Duration) { $Duration } else { 900 }
        for ($u = 100 + $b; $u -le $dur; $u += 7) {
            $script += Tap ($u - 1) "0002"                       # Down: "NO" at "practice throwing?"
            $script += (Tap $u "1000") + (Tap ($u + 1) "1000")   # lock aim / pick Bakugan
            $script += ",$($u + 3):0/0/255,$($u + 4.5):0"        # hold RT 1.5 s, release = throw
        }
        $from = 98 + $b; $every = 15
    }
    "play" { $keepOpen = $true; $dur = 3; $from = 9999 }
}
foreach ($k in $Env.Keys) { $envs[$k] = $Env[$k] }
if ($Duration) { $dur = $Duration }
if ($ShotEvery) { $every = $ShotEvery }
if ($ShotFrom -ge 0) { $from = $ShotFrom }

$name = $Route + $(if ($Route -in @("arena", "battle")) { "_$Arena" } else { "" }) + $(if ($Renderer) { "_$Renderer" } else { "" }) + $(if ($Tag) { "_$Tag" } else { "" }) + "_" + (Get-Date -Format "yyyyMMdd_HHmmss")
$out = Join-Path $root "test_runs\$name"
"run: $name ($dur s, shots from $from s every $every s)"
$res = & (Join-Path $here "run_shots.ps1") -Script $script -Duration $dur -ShotFrom $from -ShotEvery $every -OutDir $out -Renderer $Renderer -Release:$release -KeepOpen:$keepOpen -Screen:($Route -eq "name") -Full:$Full -User $User -Env $envs
if ($res.ExitedAt) { "GAME EXITED at $($res.ExitedAt) s" }
if ($res.StillRunning) { "game left open for the user (pid $($res.Pid))" }
if ($res.Shots) { & (Join-Path $here "sheet.ps1") -Dirs $out -Out (Join-Path $out "sheet.png") -Cols 6 | Out-Null }
$summary = & (Join-Path $here "log_summary.ps1") -Log (Join-Path $out "bakugan.log")
$summary | Set-Content -Encoding utf8 (Join-Path $out "summary.txt")
$summary
"shots: $($res.Shots)  sheet: $(if ($res.Shots) { Join-Path $out 'sheet.png' } else { '-' })"
"output: $out"
