# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Cut + Paste TWICE: first paste restores id, second regens.
#
# the cut clipboard slot's preferredIds path tries the ORIGINAL ids per paste. First paste
# reuses them (free from the cut delete). Second paste finds them taken (first paste
# already reused) → falls through to fresh "new_zone_N" generation per the
# Editor_MakeUniqueZoneIds spec. This avoids any closed-mapping violation while letting the
# user paste the cut content multiple times.
#
# Strategy: cut side_alerts; paste (gets side_alerts back); paste again (must get a fresh
# new_zone_N, not duplicate side_alerts). Save, dump, verify both ids present + validator
# clean.
#
# V-GATE PLAN:
#   V1: first paste — newId='side_alerts' (preferred path)
#   V2: second paste — newId='new_zone_N' (regen path because side_alerts now taken)
#   V3: post-save dump shows BOTH side_alerts AND new_zone_N (no duplicates; valid two-leaf
#       state)
#   V4: validator errors=0 (closed mapping holds across the reuse-then-regen sequence)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "cut_paste_twice"
$tracePath     = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath   = Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json"
$profilePath   = [System.IO.Path]::GetFullPath($profilePath)
$exePath       = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
$preBackup     = Get-Content -Path $profilePath -Raw -Encoding UTF8

function Take-StructuralDump {
    param([string]$Label)
    $tempDir = Join-Path $PSScriptRoot "_runs\${scenarioName}_dump_$Label"
    if (Test-Path $tempDir) { Remove-Item -Recurse -Force $tempDir }
    New-Item -ItemType Directory -Path $tempDir -Force | Out-Null
    $env:GLAZELINE_LAYOUT_DUMP_DIR = $tempDir
    try { & $exePath | Out-Null; if ($LASTEXITCODE -ne 0) { throw "dump exit $LASTEXITCODE" } }
    finally { Remove-Item env:GLAZELINE_LAYOUT_DUMP_DIR -ErrorAction SilentlyContinue }
    return Get-Content (Join-Path $tempDir "Nested_Sidebar__Dashboard.txt") -Raw -Encoding UTF8
}

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"
$WM_COMMAND = 0x0111
$CMD_CUT   = 33
$CMD_PASTE = 35
$CMD_SAVE  = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    $colRectPat = 'container-rect idx=1 depth=\d+ parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $col = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $colRectPat) {
            $col = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    # The middle of side_alerts: clear of the brand, which sits over the strip's left edge.
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "side_alerts" | Out-Null

    # Cut.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_CUT, [IntPtr]0) | Out-Null

    # First paste — preferredIds restores side_alerts.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_PASTE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $v1 = Expect-Trace $tracePath "paste kind=leaf oldId='side_alerts' newId='side_alerts'" "V1"
    $results += $v1

    # Second paste — side_alerts now taken (just restored) → regenerate.
    # The clipboard slot remains wasCut=true; preferredIds still tries
    # side_alerts first, finds collision in p.zones[], falls through
    # to fresh new_zone_N.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_PASTE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd

    # V2: second paste's newId is fresh (NOT side_alerts).
    $secondPastePat = "paste kind=leaf oldId='side_alerts' newId='(new_zone_\d+)'"
    $secondPasteFresh = $false
    $secondNewId = ''
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $secondPastePat) {
            $secondPasteFresh = $true
            $secondNewId = $Matches[1]
        }
    }
    if ($secondPasteFresh) {
        Write-Host "  V2 PASS  second paste regenerated id='$secondNewId' (side_alerts was taken)"
        $results += $true
    } else {
        Write-Host "  V2 FAIL  second paste did not regenerate (or trace pattern miss)"
        $results += $false
    }

    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

try {
    $dump = Take-StructuralDump -Label "post"

    # V3: both side_alerts AND new_zone_N present.
    $haveOriginal = ($dump -match 'zone side_alerts:') -and `
                    ($dump -match 'leaf [^\n]+ zone=side_alerts')
    $haveFresh = $false
    if ($secondNewId) {
        $haveFresh = ($dump -match "zone ${secondNewId}:") -and `
                     ($dump -match "leaf [^\n]+ zone=$secondNewId")
    }
    if ($haveOriginal -and $haveFresh) {
        Write-Host "  V3 PASS  both side_alerts (first paste) and $secondNewId (second paste) present"
        $results += $true
    } else {
        Write-Host "  V3 FAIL  haveOriginal=$haveOriginal haveFresh=$haveFresh"
        $results += $false
    }

    # V4: validator clean.
    $v4 = $dump -match 'report: valid errors=0'
    if ($v4) { Write-Host "  V4 PASS  validator errors=0 (closed mapping holds across reuse + regen)" }
    else     { Write-Host "  V4 FAIL  validator returned errors" }
    $results += $v4
}
finally {
    Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
