# Summarizes a bakugan.log: errors/warnings, how the run ended, stubs, audio health, saves,
# name prompts and the scripted pad. Default: the log of the last run in the project root.
param([string]$Log = "")
$root = Resolve-Path (Join-Path $PSScriptRoot "..\..\..")
if (-not $Log) { $Log = Join-Path $root "bakugan.log" }
if (-not (Test-Path $Log)) { "log not found: $Log"; return }
$lines = Get-Content $Log
function Count($pattern) { ($lines | Select-String -Pattern $pattern).Count }
function Last($pattern, $n = 5) { $lines | Select-String -Pattern $pattern | Select-Object -Last $n | ForEach-Object { "    " + $_.Line } }

$lastTime = if ($lines.Count) { ($lines[-1] -replace '^\[\s*([\d.]+)\].*', '$1') } else { "?" }
"== $Log"
"duration (last log time): $lastTime s, $($lines.Count) lines"
$sys = $lines | Select-Object -First 20 | Where-Object { $_ -match '\]\s(build|os|cpu|ram|gpu\d|  display\d|controllers|disk)' }
if ($sys) { "pc:"; $sys | ForEach-Object { "    " + ($_ -replace '^\[[^\]]*\]\[.\]\[[^\]]*\]\s*', '') } }
"errors [E]: $(Count '\]\[E\]')   warnings [W]: $(Count '\]\[W\]')"
Last '\]\[E\]' 8
"window closed by user: $(Count 'Window closed')"
"unimplemented/stub imports:"
$lines | Select-String -Pattern 'unimplemented|stub' | ForEach-Object { ($_.Line -replace '^\[[^\]]*\]\[.\]\[[^\]]*\]\s*', '') } | Group-Object | Sort-Object Count -Descending | Select-Object -First 10 | ForEach-Object { "    $($_.Count)x $($_.Name)" }
$audio = $lines | Select-String -Pattern 'Host audio level' | Select-Object -Last 1
"audio: $(if ($audio) { $audio.Line -replace '^.*Host audio level: ', '' } else { 'no level lines (run with --trace)' })"
"  underrun lines: $(Count 'underruns [1-9]')"
"saves (XamContentCreateEx): $(Count 'XamContentCreateEx')"
Last 'XamContentCreateEx|OpenFile.*save:' 4
"name prompts:"
Last 'XamShowKeyboardUI' 6
"renderer: $(if (Count 'native renderer ready') { 'native' } else { 'xenia (or not started)' })"
"scripted pad events: $(Count 'Scripted pad')"
"last lines:"
$lines | Select-Object -Last 3 | ForEach-Object { "    $_" }
