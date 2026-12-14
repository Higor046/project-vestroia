# Save helper for tests.
#   save.ps1 backup [name]   -> copies the current save to userdata_backup\savegame_<name|timestamp>.txt
#   save.ps1 restore [name]  -> backs up the current save (auto timestamp), then restores
#                               userdata_backup\savegame_<name>.txt (default: the base save 2026-11-13)
#   save.ps1 clear           -> backs up the current save, then removes it (game starts as a new player)
#   save.ps1 list            -> lists the backups
param([Parameter(Mandatory)][ValidateSet("backup", "restore", "clear", "list")][string]$Action, [string]$Name = "")
$root = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$saveDir = Join-Path $root "userdata\content\00000001\bakugan-title"
$save = Join-Path $saveDir "savegame.txt"
$backups = Join-Path $root "userdata_backup"
New-Item -ItemType Directory -Force $backups | Out-Null

function Backup([string]$n) {
    if (-not (Test-Path $save)) { "no current save"; return }
    if (-not $n) { $n = Get-Date -Format "yyyy-MM-dd_HHmmss" }
    $dst = Join-Path $backups "savegame_$n.txt"
    Copy-Item $save $dst -Force
    "backup -> $dst"
}

if (Get-Process Bakugan -ErrorAction SilentlyContinue) { throw "Bakugan.exe is running; close it first." }
switch ($Action) {
    "backup" { Backup $Name }
    "restore" {
        if (-not $Name) { $Name = "2026-11-13" }
        $src = Join-Path $backups "savegame_$Name.txt"
        if (-not (Test-Path $src)) { throw "not found: $src" }
        Backup ""
        New-Item -ItemType Directory -Force $saveDir | Out-Null
        Copy-Item $src $save -Force
        "restored <- $src"
    }
    "clear" { Backup ""; if (Test-Path $save) { Remove-Item $save; "save removed" } }
    "list" { Get-ChildItem $backups -Filter "savegame_*.txt" | Select-Object Name, Length, LastWriteTime | Format-Table -AutoSize }
}
