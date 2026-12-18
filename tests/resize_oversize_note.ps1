# ──────────────────────────────────────────────────────────────────────
# Free sizing, rule 4 (second half): a layout file that already asks for more room than
# there is gets a plain note in the status line, instead of being cut off silently.
#
# Works on a temporary copy of tests/fixtures/data (in tests/_runs) in which Resize Test
# Row's rt_a asks for 2000 px of a 1400 px row (1600 less the brand and clock); the fixtures
# themselves are not touched.
#
#   V1 — The oversized layout shows a note naming rt_a and how much of it is cut off, then
#        the Fill zones left with no room.
#   V2 — The unchanged fixture copy of Profile 3 shows no note (checked by a second boot).
#        (Profile 1, a column beside the brand and clock, now says it is kept in a group.)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "resize_oversize_note"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
# rt_d and rt_e are Fill: nothing is left for them.
$notePattern = '^rt_a is cut off by \d+ px\.( \d+ more zones? (is|are) cut off too\.)? rt_d and 1 more zone have no room\.$'

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
$pf = Join-Path $tmp "profiles\resize-test-row.json"
(Get-Content $pf -Raw).Replace('"row_width": 100', '"row_width": 2000') | Set-Content $pf -NoNewline
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

function Boot-Note([string]$profileName) {
    # The app reads settings.json from the data folder it was given.
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
    $ctx = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 900
    try { Sync-Editor -Hwnd $ctx.Hwnd }
    finally { Stop-Editor -Ctx $ctx }
    $lines = Select-String -Path $tracePath -Pattern 'status-note text="(.*)"' |
             ForEach-Object { $_.Matches[0].Groups[1].Value }
    if ($lines) { return @($lines)[-1] }
    return ""
}

try {
    $n1 = Boot-Note "Resize Test Row"
    $ok = $n1 -match $notePattern
    Write-Host ("  {0}  V1: oversized layout note: '{1}'" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $n1)
    $results += $ok

    $n2 = Boot-Note "Profile 3"
    $ok = $n2 -eq ""
    Write-Host ("  {0}  V2: clean layout note: '{1}'" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $n2)
    $results += $ok
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
