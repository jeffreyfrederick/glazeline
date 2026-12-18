# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Cut a zone.
#
# Tests leaf path: Cut composes Copy (populates clipboard) + PerformDeleteMutation (no
# modal). The clipboard is the safety net for the move-like semantic; the deleted zone is
# immediately pasteable.
#
# Strategy:
#   1. Select side_alerts via click.
#   2. Fire cmd 33 (Cut).
#   3. Verify the cut+copy+delete trace sequence fired.
#   4. Save, dump → side_alerts gone from tree AND zones[]; tree leaves count drops from 7
#      to 6.
#   5. (Roundtrip not asserted in this gate — paste-after-cut is covered structurally by
#      the existing copy_paste_zone gate's mechanics; cut just composes a known-good delete
#      with a known-good copy.)
#
# V-GATE PLAN:
#   V1: cut trace fires (kind=leaf id='side_alerts' wasPopulated=0)
#   V2: copy trace fires (kind=leaf zonesInSlot=1) — composition's first half
#   V3: delete trace fires (kind=leaf id='side_alerts' wasPopulated=
#       0) composition's second half
#   V4: post-save dump shows side_alerts removed from BOTH zones[] and the layout
#       (closed-mapping cleanup runs via Editor_PerformDeleteMutation's existing logic)
#   V5: leaves count 7 → 6 (validator clean)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "cut_zone"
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
$CMD_CUT  = 33
$CMD_SAVE = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    # Click side_alerts to select it (column's top leaf, canvas y 0-72).
    $colRectPat = 'container-rect idx=1 depth=\d+ parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $col = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $colRectPat) {
            $col = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $col) {
        Write-Host "  SETUP FAIL  no container-rect for column"
        $results += $false
    } else {
        # The middle of side_alerts: clear of the brand, which sits over the strip's left edge.
        Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "side_alerts" | Out-Null

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_CUT, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd

        $v1 = Expect-Trace $tracePath "cut kind=leaf id='side_alerts' wasPopulated=0" "V1"
        $results += $v1

        $v2 = Expect-Trace $tracePath "copy id='side_alerts' kind=leaf zonesInSlot=1" "V2"
        $results += $v2

        $v3 = Expect-Trace $tracePath "delete kind=leaf id='side_alerts' wasPopulated=0 parentSelectIdx=\d+" "V3"
        $results += $v3

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

try {
    $dump = Take-StructuralDump -Label "post"

    # V4: side_alerts gone from BOTH zones[] and layout (closed-mapping
    # cleanup via Editor_PerformDeleteMutation).
    $hasZone = $dump -match 'zone side_alerts:'
    $hasLeaf = $dump -match 'leaf [^\n]+ zone=side_alerts'
    $v4 = -not ($hasZone -or $hasLeaf)
    if ($v4) { Write-Host "  V4 PASS  side_alerts removed from both layout AND zones[]" }
    else     { Write-Host "  V4 FAIL  side_alerts still present (hasZone=$hasZone hasLeaf=$hasLeaf)" }
    $results += $v4

    # V5: leaves count 7 → 6, validator clean.
    $v5 = ($dump -match 'tree=row containers=3 leaves=6') -and `
          ($dump -match 'report: valid errors=0')
    if ($v5) { Write-Host "  V5 PASS  leaves=6, validator errors=0" }
    else     { Write-Host "  V5 FAIL  expected leaves=6 + errors=0" }
    $results += $v5
}
finally {
    Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
