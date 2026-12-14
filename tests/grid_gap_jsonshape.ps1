# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — JSON gap shape preservation.
#
# Two assertions:
#   V1 — A legacy single-gap profile (dashboard-2x2: "gap": 6) survives
#        parse + save with the shorthand intact. After a no-op save, the
#        on-disk JSON contains "gap": 6 and NOT "rowGap"/"columnGap".
#   V2 — An asymmetric-gap profile (grid-asym-gaps-p28: rowGap=20
#        columnGap=4) survives parse + save with both keys intact. After
#        a no-op save, the on-disk JSON contains "rowGap": 20 and
#        "columnGap": 4 and NOT a single "gap" line.
#
# Together these prove the serializer's shorthand-when-equal branch (config_parse.cpp
# SerializeProfileLayoutInner) routes both shapes correctly through the round-trip.
#
# Note: the canonical save normalizes key order + whitespace, so a byte-identical file-hash
# assertion is NOT valid (per the same caveat documented in
# container_drag_undo_roundtrip.ps1). Instead this gate inspects the relevant keys/lines
# only.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "grid_gap_jsonshape"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$WM_COMMAND = 0x0111
$CMD_SAVE   = 9

function Save-And-Read {
    param(
        [string]$ProfileName,
        [string]$ProfilePath
    )
    $backup = Get-Content -Path $ProfilePath -Raw -Encoding UTF8
    $ctx = Boot-Editor -ProfileName $ProfileName -TracePath $tracePath
    try {
        Start-Sleep -Milliseconds 200
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 350
    }
    finally {
        Stop-Editor -Ctx $ctx
    }
    $saved = Get-Content -Path $ProfilePath -Raw -Encoding UTF8
    Set-Content -Path $ProfilePath -Value $backup -NoNewline -Encoding UTF8
    return $saved
}

$legacyPath = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\profiles\dashboard-2x2.json"))
$asymPath   = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\profiles\grid-asym-gaps-p28.json"))

$results = @()

# V1 — legacy single-gap survives as shorthand.
$legacySaved = Save-And-Read -ProfileName "Dashboard 2x2" -ProfilePath $legacyPath
$v1a = $legacySaved -match '"gap":\s*6'
$v1b = -not ($legacySaved -match '"rowGap":')
$v1c = -not ($legacySaved -match '"columnGap":')
$v1  = $v1a -and $v1b -and $v1c
if ($v1) {
    Write-Output "  PASS  V1: legacy single-gap profile saved as shorthand 'gap': 6 (no rowGap/columnGap keys)"
} else {
    Write-Output ("  FAIL  V1: shorthand=$v1a, no_rowGap=$v1b, no_columnGap=$v1c")
}
$results += $v1

# V2 — asymmetric gap survives with both keys.
$asymSaved = Save-And-Read -ProfileName "Grid Asym Gaps P28" -ProfilePath $asymPath
$v2a = $asymSaved -match '"rowGap":\s*20'
$v2b = $asymSaved -match '"columnGap":\s*4'
# A bare "gap": (without rowGap/columnGap prefix) would be wrong here.
# Use a negative lookbehind via a manual check: no top-level "gap" sibling.
$v2c = $true
foreach ($line in ($asymSaved -split "`n")) {
    if ($line -match '^\s*"gap":') { $v2c = $false; break }
}
$v2  = $v2a -and $v2b -and $v2c
if ($v2) {
    Write-Output "  PASS  V2: asymmetric profile saved with rowGap=20 + columnGap=4 (no shorthand 'gap' line)"
} else {
    Write-Output ("  FAIL  V2: rowGap20=$v2a, columnGap4=$v2b, no_shorthand=$v2c")
}
$results += $v2

$passes = ($results | Where-Object { $_ }).Count
$total  = $results.Count
if ($passes -eq $total) {
    Write-Output "PASS: $scenarioName -- $passes/$total"
    exit 0
} else {
    Write-Output "FAIL: $scenarioName -- $passes/$total"
    exit 1
}
