# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Add Zone basic.
#
# Tests clicking Edit→Add Zone (cmd 30) creates a new leaf zone in the active profile
# and auto-selects it.
#
# Profile: "Nested Sidebar + Dashboard". Pre-add baseline (per the committed dump) — 3
# containers, 7 leaves. After Add Zone with the nested column (debug 1) selected, the new
# zone should appear as a 4th leaf parented to that column.
#
# Strategy:
#   1. Click the nested column's tab so it becomes the selected container (uses the
#      just-shipped tab-select path).
#   2. PostMessage WM_COMMAND cmd=30 — the same cmd the Edit menu item and the tool-rail
#      TRC_AddZone button both dispatch.
#   3. Read the HOVER-channel "add-zone" trace emit to assert the new zone landed in the
#      expected parent + got selected.
#   4. Save (cmd 9), force-kill, run offline structural dump, assert the saved profile has
#      one more zone with the generated id under the expected container.
#
# V-GATE PLAN:
#   V1: add-zone trace emit fires (proves the cmd reached the handler).
#   V2: trace's selectIdx is the new zone's debugRect (proves selection follows the new
#       node).
#   V3: post-save structural dump shows the new "zone 1" leaf in the nested column
#       (parent=1), proving the add + save round-trip persists the structural change.
# ──────────────────────────────────────────────────────────────────────

# (The layout dump is rooted at the strip: strip 0, brand 1, this layout's root 2 as a group,
# since its gap stays its own; so the nested column is debug 3 and the grid debug 7.)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "add_zone_basic"
$tracePath     = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath   = Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json"
$profilePath   = [System.IO.Path]::GetFullPath($profilePath)
$exePath       = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path

$preBackup = Get-Content -Path $profilePath -Raw -Encoding UTF8

function Take-StructuralDump {
    param([string]$Label)
    $tempDir = Join-Path $PSScriptRoot "_runs\${scenarioName}_dump_$Label"
    if (Test-Path $tempDir) { Remove-Item -Recurse -Force $tempDir }
    New-Item -ItemType Directory -Path $tempDir -Force | Out-Null
    $env:GLAZELINE_LAYOUT_DUMP_DIR = $tempDir
    try {
        & $exePath | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "dump exit code $LASTEXITCODE" }
    } finally {
        Remove-Item env:GLAZELINE_LAYOUT_DUMP_DIR -ErrorAction SilentlyContinue
    }
    return Get-Content (Join-Path $tempDir "Nested_Sidebar__Dashboard.txt") -Raw -Encoding UTF8
}

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"

$WM_COMMAND = 0x0111
$CMD_ADD    = 30
$CMD_SAVE   = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath

$results = @()
$dumpDiffersFromPre = $false

try {
    # Step 1: select the nested column container via tab-click.
    $tabPat = 'tab-rect idx=1 depth=\d+ isContainer=1 parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $tab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat) {
            $tab = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $tab) {
        Write-Host "  SETUP FAIL  tab idx=1 not found"
        $results += $false
    } else {
        Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
        Sync-Editor -Hwnd $ctx.Hwnd

        # Step 2: dispatch cmd 30 (Add Zone).
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_ADD, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd

        # V1: trace emit confirms the handler fired.
        # MSVC %p prints uppercase hex without the 0x prefix (e.g.,
        # "0000029B064F3960"). Pattern accepts any hex chars after the
        # `parent=` literal.
        $addPat = "add-zone id='([^']+)' parent=[0-9A-Fa-f]+ selectIdx=(-?\d+)"
        $hit = $null
        foreach ($line in Get-Content $tracePath) {
            if ($line -match $addPat) {
                $hit = @{ Id = $Matches[1]; SelIdx = [int]$Matches[2] }
            }
        }
        if ($null -eq $hit) {
            Write-Host "  V1 FAIL  add-zone trace emit absent"
            $results += $false; $results += $false
        } else {
            Write-Host "  V1 PASS  add-zone fired (id='$($hit.Id)' selIdx=$($hit.SelIdx))"
            $results += $true

            # V2: selectIdx > 0 (new debugRect found by id scan).
            if ($hit.SelIdx -ge 0) {
                Write-Host "  V2 PASS  new zone auto-selected (selIdx=$($hit.SelIdx))"
                $results += $true
            } else {
                Write-Host "  V2 FAIL  selectIdx=$($hit.SelIdx) — new zone not located in debugRects"
                $results += $false
            }
        }

        # Save the profile so the offline dump can verify persistence.
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

# V3: dump the post-save state and check the new zone landed.
try {
    $postDump = Take-StructuralDump -Label "post"
    # Expect: a line like "zone zone 1: ..." AND a debug entry like
    # "leaf d=... parent=1 zone=zone 1 ..." (parent=1 because we
    # added under the nested column at debug index 1).
    $zoneEmit  = $postDump -match 'zone zone 1:'
    $leafEmit  = $postDump -match 'leaf d=\d+ parent=3 zone=zone 1'
    if ($zoneEmit -and $leafEmit) {
        Write-Host "  V3 PASS  zone 1 persisted as a leaf under nested column (parent=1)"
        $results += $true
    } else {
        Write-Host "  V3 FAIL  zoneEmit=$zoneEmit leafEmit=$leafEmit"
        $results += $false
    }
}
finally {
    # Always restore the profile JSON so the dev's slate isn't left
    # mutated by this gate. Even on V3 success the saved file is in
    # canonical-serializer form, not the hand-authored form.
    Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    exit 1
}
