# Pre-push guard for Project Vestroia: fails if git would publish anything from the game disc or
# generated from it (recompiled code, translated shaders, decrypted images), saves, or big blobs.
#   check_repo.ps1            checks tracked + staged files (git ls-files)
# Exit code 1 and a list of offending files on failure.
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Push-Location $root
try {
    $files = git ls-files --cached
    if ($LASTEXITCODE) { throw "git ls-files failed" }
    $bad = @()
    foreach ($f in $files) {
        $reason = $null
        if ($f -match '\.(xex|iso|arc|past|pam|dmp)$') { $reason = "game/disc or dump file" }
        elseif ($f -match '^(game|subtitles|hd|mods|ppc|shaders_pc|userdata[^/]*|build[^/]*|dist|test_runs|logs)/') { $reason = "generated / game-derived / player data folder" }
        elseif ($f -match '(^|/)image\.bin$') { $reason = "decrypted executable image" }
        elseif ($f -match 'ppc_recomp\.|ppc_func_mapping|shader_cache\.cpp|d3d_trace_gen\.cpp|stubs\.gen\.cpp') { $reason = "generated from the game" }
        elseif ($f -match '\.xdbf$|(^|/)unlocked\.tsv$') { $reason = "achievements of the game / player data" }
        elseif ($f -match '(^|/)savegame') { $reason = "save file" }
        elseif ($f -match '(^|/)(google_client[^/]*|client_secret[^/]*\.json|google\.dat)$') { $reason = "Google key or sign-in" }
        elseif ((Test-Path -LiteralPath $f) -and (Get-Item -LiteralPath $f).Length -gt 5MB) { $reason = "larger than 5 MB" }
        if ($reason) { $bad += "  $f  ($reason)" }
    }
    # No e-mail addresses in our files (commits use the GitHub noreply address); noreply/example are fine.
    # third_party/ is upstream code kept verbatim: its copyright notices (authors' addresses) must stay.
    $hits = git grep -I -n -o -E "[A-Za-z0-9._%+-]+@[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)*\.[A-Za-z]{2,}" -- . ':!third_party/' 2>$null
    foreach ($h in $hits) {
        if ($h -notmatch 'noreply|example\.(com|org)') { $bad += "  $h  (e-mail address)" }
    }
    # Google keys, client IDs and tokens (docs/GOOGLE_DRIVE.md). The line itself is not printed.
    $keys = git grep -I -l -E "GOCSPX-[A-Za-z0-9_-]{8,}|[0-9]{6,}-[a-z0-9]{16,}\.apps\.googleusercontent\.com|ya29\.[A-Za-z0-9_-]{20,}|1//0[A-Za-z0-9_-]{20,}" -- . 2>$null
    foreach ($k in $keys) { $bad += "  $k  (Google key, ID or token)" }
    if ($bad) {
        "check_repo: FAILED - these files must not be published:"
        $bad
        exit 1
    }
    "check_repo: OK ($($files.Count) tracked files, nothing game-derived)"
}
finally { Pop-Location }
exit 0
