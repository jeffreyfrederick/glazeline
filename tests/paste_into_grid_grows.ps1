# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Paste into a full Grid auto-grows the grid.
#
# Tests grid-grow path: the inlined auto-grow primitive in Editor_PasteFromClipboard
# mirrors the one in Add Zone / Add Container / DnD cross-container. Fourth caller of the
# same math.
#
# Strategy: copy a zone (side_alerts), select the full 2×2 grid container, paste. The grid
# grows 2×2 → 2×3 and the pasted leaf lands at cell=(0,2) with a fresh id.
# ──────────────────────────────────────────────────────────────────────

# (The layout dump is rooted at the strip: strip 0, brand 1, this layout's root 2 as a group,
# since its gap stays its own; so the nested column is debug 3 and the grid debug 7.)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "paste_into_grid_grows"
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
$CMD_COPY  = 34
$CMD_PASTE = 35
$CMD_SAVE  = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {

    # Click side_alerts to select + Copy.
    $colRectPat = 'container-rect idx=1 depth=\d+ parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $col = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $colRectPat) {
            $col = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    # The middle of side_alerts: clear of the brand, which sits over the strip's left edge.
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "side_alerts" | Out-Null
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_COPY, [IntPtr]0) | Out-Null

    # Now select the grid container via tab-click.
    $tabPat = 'tab-rect idx=5 depth=\d+ isContainer=1 parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $tab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat) {
            $tab = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))

    # Paste into the selected grid.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_PASTE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd

    $v1 = Expect-Trace $tracePath "paste kind=leaf oldId='side_alerts' newId='new_zone_\d+' selectIdx=\d+" "V1"
    $results += $v1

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

    # V2: Grid grew 2x2 → 2x3.
    $v2 = $dump -match 'container grid d=2 parent=2 outer=[^\n]+grid=2x3 gap=6'
    if ($v2) { Write-Host "  V2 PASS  Grid auto-grew to 2x3 (was 2x2)" }
    else     { Write-Host "  V2 FAIL  Grid did not auto-grow" }
    $results += $v2

    # V3: pasted leaf in the grid (parent=5) at cell=0,2.
    $v3 = ($dump -split "`n" | Where-Object {
        $_ -match '^debug \d+: leaf d=2 parent=7 zone=new_zone_\d+[^\n]+cell=0,2'
    }).Count -gt 0
    if ($v3) { Write-Host "  V3 PASS  pasted leaf inside grid at cell=0,2" }
    else     { Write-Host "  V3 FAIL  pasted leaf not at expected cell" }
    $results += $v3
}
finally {
    Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
