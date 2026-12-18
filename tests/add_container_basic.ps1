# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Add Container basic.
#
# Tests Edit→Add Container (cmd 31) creates a new empty container in the active
# profile and auto-selects it via pointer-identity match (containers have no zoneId, so the
# post-rebuild debugRects scan keys on editChild pointer rather than the Add-Zone gate's
# zoneId match).
#
# Profile: "Nested Sidebar + Dashboard". Pre-add baseline (per the committed dump) — 3
# containers, 7 leaves. After Add Container with the nested column (debug 1) selected, the
# new container should appear as a 4th container parented to that column.
#
# V-GATE PLAN:
#   V1: add-container trace emit fires.
#   V2: trace's selectIdx >= 0 (pointer-identity match found the new rect in the rebuilt
#       debugRects).
#   V3: post-save structural dump shows containers count rose to 4.
#   V4: the new container is EMPTY — no leaves parented to its debug index. (Empty
#       container is a valid intermediate state per the audit; user fills it with
#       subsequent adds or DnD.)
# ──────────────────────────────────────────────────────────────────────

# (The layout dump is rooted at the strip: strip 0, brand 1, this layout's root 2 as a group,
# since its gap stays its own; so the nested column is debug 3 and the grid debug 7.)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "add_container_basic"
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
$CMD_ADD_C  = 31
$CMD_SAVE   = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    # Select the nested column container (debug 1) via tab-click.
    $tabPat = 'tab-rect idx=1 depth=\d+ isContainer=1 parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $tab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat) {
            $tab = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $tab) {
        Write-Host "  SETUP FAIL  no tab-rect idx=1"
        $results += $false
    } else {
        Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
        Sync-Editor -Hwnd $ctx.Hwnd

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_ADD_C, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd

        # V1 + V2 from trace.
        $addPat = "add-container parent=([0-9A-Fa-f]+) newChild=([0-9A-Fa-f]+) selectIdx=(-?\d+)"
        $hit = $null
        foreach ($line in Get-Content $tracePath) {
            if ($line -match $addPat) {
                $hit = @{ Parent = $Matches[1]; NewChild = $Matches[2]; SelIdx = [int]$Matches[3] }
            }
        }
        if ($null -eq $hit) {
            Write-Host "  V1 FAIL  add-container trace absent"
            $results += $false; $results += $false
        } else {
            Write-Host "  V1 PASS  add-container fired (parent=$($hit.Parent.Substring(0,8))… selIdx=$($hit.SelIdx))"
            $results += $true
            if ($hit.SelIdx -ge 0) {
                Write-Host "  V2 PASS  new container auto-selected (selIdx=$($hit.SelIdx) via pointer match)"
                $results += $true
            } else {
                Write-Host "  V2 FAIL  selectIdx=$($hit.SelIdx) — editChild pointer didn't match any rebuilt debugRect"
                $results += $false
            }
        }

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

    # V3: containers count rose to 4 (was 3 pre-add).
    $v3 = $dump -match 'tree=row containers=4 leaves=7'
    if ($v3) { Write-Host "  V3 PASS  containers count rose to 4 (was 3)" }
    else     { Write-Host "  V3 FAIL  containers count did not rise — header should read containers=4 leaves=7" }
    $results += $v3

    # V4: new container is empty. Find container lines and check the
    # new one's debug idx has no children. Pre-add the row containers
    # are debug 0 (root) + 1 (column) + 5 (grid); the new container
    # under debug 1 (column) will land at debug index 5 (between the
    # column's existing leaves 2-4 and the grid that was 5 → 9).
    # Cleanest test: the new "container row" line at parent=1 has
    # NO subsequent leaf lines with parent equal to its debug index.
    $newContainerLine = $dump -split "`n" | Where-Object {
        $_ -match '^debug (\d+): container row d=3 parent=3 '
    } | Select-Object -First 1
    if ($null -eq $newContainerLine) {
        Write-Host "  V4 FAIL  no 'container row d=3 parent=3' line — new container not placed under column"
        $results += $false
    } else {
        $newContainerLine -match '^debug (\d+): ' | Out-Null
        $newIdx = [int]$Matches[1]
        # No leaf or container lines should have parent=$newIdx.
        $childPat = "parent=$newIdx "
        $hasChildren = ($dump -split "`n" | Where-Object {
            $_ -match "^debug \d+: (leaf|container) " -and $_ -match $childPat
        }).Count -gt 0
        if (-not $hasChildren) {
            Write-Host "  V4 PASS  new container (debug $newIdx) is empty — zero leaves parented to it"
            $results += $true
        } else {
            Write-Host "  V4 FAIL  new container (debug $newIdx) has children — should be empty"
            $results += $false
        }
    }
}
finally {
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
