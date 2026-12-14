# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Delete a selected zone.
#
# Tests zone path: selecting a zone (leaf) and dispatching cmd 32 (or VK_DELETE) erases the
# LayoutChild AND the matching ZoneConfig from p.zones[]. Inspector flushes, drag cancels,
# parent re-selects (zoom out one level), profile becomes dirty, persistence stays draft
# until Ctrl+S.
#
# Profile: "Nested Sidebar + Dashboard". The nested column's first leaf is `side_alerts`
# (debug 2 per the committed baseline dump). Click its body to select it, fire cmd 32,
# save, dump, and verify.
#
# V-GATE PLAN:
#   V1: delete trace fires (kind=leaf id='side_alerts').
#   V2: post-save dump no longer contains "zone side_alerts:" (ZoneConfig was removed from
#       zones[]).
#   V3: post-save dump no longer contains "leaf .* zone=side_alerts" (LayoutChild was
#       removed from the tree).
#   V4: leaves count dropped by 1 (was 7, becomes 6).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "delete_zone"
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
$CMD_DELETE = 32
$CMD_SAVE   = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    Start-Sleep -Milliseconds 200

    # Locate side_alerts body via its container-rect emit. The leaf
    # body coords come from the inspector-trace channel: per-frame
    # debugRects don't publish to HOVER, but we can compute side_alerts'
    # client-space rect from the nested column's container-rect.
    # side_alerts is the first child of the column (debug 2) at
    # canvas (0,0,240,72) per the dump. Use a click well inside the
    # column's TOP region.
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
        # side_alerts is the column's first leaf, top portion. Click
        # at column.x + 30, column.y + 10 — well inside side_alerts'
        # body (canvas y 0-72 maps to upper region of column).
        $clickX = $col.X + 30
        $clickY = $col.Y + 10
        Click-At -Hwnd $ctx.Hwnd -X $clickX -Y $clickY
        Start-Sleep -Milliseconds 150

        # Verify side_alerts is selected via hover-select trace.
        $selPat = "hover-select: prev=-?\d+ new=\d+ depth=\d+ container=0 \(click\)"
        $selOk = $false
        foreach ($line in Get-Content $tracePath) { if ($line -match $selPat) { $selOk = $true } }
        if (-not $selOk) {
            Write-Host "  SETUP FAIL  no leaf-selection trace after click"
            $results += $false
        }

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_DELETE, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 300

        # V1: delete trace fires with id matching side_alerts.
        $v1 = Expect-Trace $tracePath "delete kind=leaf id='side_alerts' wasPopulated=0 parentSelectIdx=\d+" "V1"
        $results += $v1

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 400
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

try {
    $dump = Take-StructuralDump -Label "post"

    # V2: ZoneConfig gone from zones[].
    $v2 = -not ($dump -match 'zone side_alerts:')
    if ($v2) { Write-Host "  V2 PASS  side_alerts ZoneConfig removed from zones[]" }
    else     { Write-Host "  V2 FAIL  side_alerts still present in zones[] — cleanup didn't fire" }
    $results += $v2

    # V3: LayoutChild gone from tree.
    $v3 = -not ($dump -match 'leaf [^\n]+ zone=side_alerts')
    if ($v3) { Write-Host "  V3 PASS  side_alerts LayoutChild removed from tree" }
    else     { Write-Host "  V3 FAIL  side_alerts LayoutChild still in tree" }
    $results += $v3

    # V4: leaves count dropped by 1 (7 → 6).
    $v4 = $dump -match 'tree=row containers=3 leaves=6'
    if ($v4) { Write-Host "  V4 PASS  leaves count dropped to 6 (was 7)" }
    else     { Write-Host "  V4 FAIL  leaves count incorrect — header should read containers=3 leaves=6" }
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
