# Launches build\Bakugan.exe with an optional input script and captures the game window every
# few seconds (PrintWindow, so other windows on top don't matter; a minimized window is restored
# without focus). Shots are named s<second>.png (integer seconds: keep ShotEvery >= 1).
param(
    [string]$Script = "",
    [int]$Duration = 120,
    [double]$ShotFrom = 45,
    [double]$ShotEvery = 3,
    [Parameter(Mandatory)][string]$OutDir,
    [string]$Renderer = "",          # "" = default (native); "xenia" = Xenia GPU module
    [switch]$Release,                # hand the pad back to the user after the script's last step
    [switch]$KeepOpen,               # don't kill the game at the end of Duration
    [switch]$Screen,                 # capture the screen area of the window (includes overlays like the name screen)
    [switch]$Full,                   # keep shots at full window size (default: half size)
    [string]$User = "",              # data folder for this run (default: userdata, the player's own save)
    [hashtable]$Env = @{}            # extra environment variables for the game
)
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public class BkWin { [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags); }
"@
$root = Resolve-Path (Join-Path $PSScriptRoot "..\..\..")
New-Item -ItemType Directory -Force $OutDir | Out-Null
Remove-Item (Join-Path $OutDir "*.png") -ErrorAction SilentlyContinue

$set = @{}
if ($Renderer) { $set["BAKUGAN_RENDERER"] = $Renderer }
if ($Script) { $set["BAKUGAN_INPUT_SCRIPT"] = $Script }
if ($Release) { $set["BAKUGAN_INPUT_SCRIPT_RELEASE"] = "1" }
# Unattended runs open the window behind the others, without taking the focus (the game only reads the
# keyboard from its own window, so typing elsewhere does not reach it). Runs handed to the player do not.
if (-not $Release -and -not $KeepOpen -and -not $Screen) { $set["BAKUGAN_TEST_BACKGROUND"] = "1" }
foreach ($k in $Env.Keys) { $set[$k] = $Env[$k] }
foreach ($k in $set.Keys) { Set-Item "Env:$k" $set[$k] }
try {
    # The Xenia GPU module is only in the build_xenia\ variant (build_xenia.cmd).
    $exe = if ($Renderer -eq "xenia") { Join-Path $root "build_xenia\Bakugan.exe" } else { Join-Path $root "build\Bakugan.exe" }
    if (-not (Test-Path $exe)) { throw "$exe not found (Xenia variant: run build_xenia.cmd)" }
    $gameArgs = "--trace"
    if ($User) { $gameArgs += " --user `"$User`"" }
    $p = Start-Process -FilePath $exe -WorkingDirectory $root -ArgumentList $gameArgs -PassThru
} finally {
    foreach ($k in $set.Keys) { Remove-Item "Env:$k" -ErrorAction SilentlyContinue }
}
$start = Get-Date
$next = $ShotFrom
$exited = $null
while (((Get-Date) - $start).TotalSeconds -lt $Duration) {
    $t = ((Get-Date) - $start).TotalSeconds
    if ($p.HasExited) { $exited = [int]$t; break }
    if ($t -ge $next) {
        $p.Refresh()
        $h = $p.MainWindowHandle
        if ($h -ne [IntPtr]::Zero) {
            if ([BkWin]::IsIconic($h)) { [void][BkWin]::ShowWindow($h, 4); Start-Sleep -Milliseconds 300 }
            $r = New-Object BkWin+RECT
            [void][BkWin]::GetWindowRect($h, [ref]$r)
            $w = $r.R - $r.L; $hh = $r.B - $r.T
            if ($w -gt 0 -and $hh -gt 0) {
                $bmp = New-Object System.Drawing.Bitmap $w, $hh
                $g = [System.Drawing.Graphics]::FromImage($bmp)
                if ($Screen) { $g.CopyFromScreen($r.L, $r.T, 0, 0, $bmp.Size) }
                else { $dc = $g.GetHdc(); [void][BkWin]::PrintWindow($h, $dc, 2); $g.ReleaseHdc($dc) }
                $scale = if ($Full) { 1 } else { 2 }
                $small = New-Object System.Drawing.Bitmap $bmp, ([int]($w / $scale)), ([int]($hh / $scale))
                $small.Save(("{0}\s{1:000}.png" -f $OutDir, [int]$t), [System.Drawing.Imaging.ImageFormat]::Png)
                $g.Dispose(); $bmp.Dispose(); $small.Dispose()
            }
        }
        $next += $ShotEvery
    }
    Start-Sleep -Milliseconds 200
}
if (-not $KeepOpen -and -not $p.HasExited) { Stop-Process -Id $p.Id -Force; Start-Sleep -Milliseconds 500 }
if (Test-Path (Join-Path $root "bakugan.log")) { Copy-Item (Join-Path $root "bakugan.log") (Join-Path $OutDir "bakugan.log") -Force }
[pscustomobject]@{ Shots = (Get-ChildItem (Join-Path $OutDir "*.png") -ErrorAction SilentlyContinue).Count; ExitedAt = $exited; Pid = $p.Id; StillRunning = -not $p.HasExited }
