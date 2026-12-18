# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Add Zone into a full Grid container auto-grows the grid.
#
# Regression coverage. When the selected container is a Grid that's already at capacity
# (e.g., 2x2 with 4 leaves), adding a new zone needs to grow the grid by one row (or one
# column for single-row grids) before the push_back; otherwise the layout solver places the
# overflowed cell PAST the grid's outer rect — visually the new zone hangs below the
# artboard.
#
# Mirrors the DnD cross-container Grid auto-grow primitive (editor_input.cpp).
#
# Profile: "Nested Sidebar + Dashboard". Pre-add: Grid1 (debug 5) is 2x2 with main_a/b/c/d.
# Select Grid1 via tab, Add Zone, save, dump, assert:
#   • Grid grew from 2x2 to 2x3 (rows incremented).
#   • New leaf is parented to the grid (parent=5).
#   • New leaf lands at cell=0,2 (the newly-grown row's first cell), not past the grid's
#     bounds.
#   • Post-add structural-validator emits no "placed past grid" warning (the symptom of the
#     pre-fix bug).
# ──────────────────────────────────────────────────────────────────────

# (The layout dump is rooted at the strip: strip 0, brand 1, this layout's root 2 as a group,
# since its gap stays its own; so the nested column is debug 3 and the grid debug 7.)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "add_zone_into_grid_grows"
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
$CMD_ADD    = 30
$CMD_SAVE   = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    # Select the GRID container (debug 5) via tab-click.
    $tabPat = 'tab-rect idx=5 depth=\d+ isContainer=1 parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $tab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat) {
            $tab = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $tab) {
        Write-Host "  SETUP FAIL  no tab-rect idx=5"
        $results += $false
    } else {
        Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
        Sync-Editor -Hwnd $ctx.Hwnd

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_ADD,  [IntPtr]0) | Out-Null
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

    # V1: Grid grew from 2x2 to 2x3.
    $v1 = $dump -match 'container grid d=2 parent=2 outer=[^\n]+grid=2x3 gap=6'
    if ($v1) { Write-Host "  V1 PASS  Grid auto-grew to 2x3 (was 2x2)" }
    else     { Write-Host "  V1 FAIL  Grid did not auto-grow (expected grid=2x3)" }
    $results += $v1

    # V2: new leaf parented to the grid (parent=5).
    $v2 = $dump -match 'leaf d=2 parent=7 zone=zone 1'
    if ($v2) { Write-Host "  V2 PASS  zone 1 is parented to Grid1 (parent=5)" }
    else     { Write-Host "  V2 FAIL  zone 1 not under parent=5" }
    $results += $v2

    # V3: new leaf lands at cell=0,2 (newly-grown row, not past the grid).
    $v3 = $dump -match 'leaf d=2 parent=7 zone=zone 1[^\n]+cell=0,2 span=1x1'
    if ($v3) { Write-Host "  V3 PASS  zone 1 placed at cell=0,2 in the grown row" }
    else     { Write-Host "  V3 FAIL  zone 1 not at cell=0,2" }
    $results += $v3

    # V4: NO "placed past grid" warning (the pre-fix symptom).
    $v4 = -not ($dump -match 'placed past grid')
    if ($v4) { Write-Host "  V4 PASS  no 'placed past grid' warning" }
    else     { Write-Host "  V4 FAIL  validator still emits 'placed past grid' — overflow not contained" }
    $results += $v4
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
