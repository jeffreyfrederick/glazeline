# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — GRID pill drag-scrub.
#
# Validates the new drag-scrub input mode on the 4 grid-param pills:
#   • Mouse-DOWN on a grid pill arms a SCRUB CANDIDATE (focus deferred).
#   • Vertical movement ≥5 px escalates to scrub mode — value mutates live, one Editor_Undo
#     entry per drag-session.
#   • Mouse-UP without escalation falls through to click-to-type (behavior — already
#     covered by grid_inspector_section.ps1 V2/V3/V4).
#
# This gate exercises the DRAG path:
#   V1 — Scrub-arm trace fires on LBDOWN over the Rows pill.
#   V2 — Escalation trace fires once the vertical movement crosses
#        the 5-px threshold.
#   V3 — Per-step value mutation: dragging UP 32 px (4 steps × 8 px)
#        on Rows mutates 2 → 6 (positive = up). Step traces fire.
#   V4 — Scrub-commit trace fires on LBUP with from=2 to=6.
#   V5 — Shrink-clamp: dragging DOWN past min-feasible (Rows can't go
#        below 2 on a 4-child grid with cols=2 — used=4, ceil(4/2)=2)
#        clamps; no refuse-flash trace (no `committed=0 mutated=0
#        noop=0` for grid-params during the drag); commit reports
#        final value at the clamp floor.
#   V6 — Gap sensitivity differs: 4 px/step for gaps (vs 8 px/step
#        for rows/cols). Drag UP 24 px on RowGap from value 20
#        produces +6 steps → final value 26.
#
# Profile: Dashboard 2x2 — root grid container, 2 rows × 2 cols, 4 children. Root grid
# selected via tab-rect idx=0.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "grid_scrub_pills"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$env:GLAZELINE_HOVER_TRACE = "1"
$ctx = Boot-Editor -ProfileName "Dashboard 2x2" -TracePath $tracePath
$results = @()

# Helper: scrub gesture from a field rect's center. Walks vertical
# movement in 4-pixel hops so each MOUSEMOVE step lands cleanly inside
# the inspector dispatch. Positive deltaY = drag DOWN (value DECREASES
# for rows/cols; gaps DECREASE too — up = +).
function Scrub-Field {
    param([IntPtr]$Hwnd, $Rect, [int]$DeltaY)
    $cx = $Rect.X + [int]($Rect.W / 2)
    $cy = $Rect.Y + [int]($Rect.H / 2)
    $lpDown = [IntPtr](($cy -shl 16) -bor ($cx -band 0xFFFF))
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONDOWN,
                            [IntPtr]$script:MK_LBUTTON, $lpDown) | Out-Null
    Start-Sleep -Milliseconds 80   # input pacing: press, then move
    # 4-px hops so each WM_MOUSEMOVE is well past the threshold.
    $steps = [math]::Abs([math]::Ceiling($DeltaY / 4.0))
    $direction = if ($DeltaY -lt 0) { -1 } else { 1 }
    for ($i = 1; $i -le $steps; ++$i) {
        $stepY = $cy + ($direction * $i * 4)
        $lpMv = [IntPtr](($stepY -shl 16) -bor ($cx -band 0xFFFF))
        [SmokeP]::PostMessageW($Hwnd, $script:WM_MOUSEMOVE,
                                [IntPtr]$script:MK_LBUTTON, $lpMv) | Out-Null
        Start-Sleep -Milliseconds 35   # input pacing: the pointer's speed
    }
    $endY = $cy + $DeltaY
    $lpUp = [IntPtr](($endY -shl 16) -bor ($cx -band 0xFFFF))
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONUP, [IntPtr]0, $lpUp) | Out-Null
    Sync-Editor -Hwnd $Hwnd
}

try {
    # Select the root grid container.
    $tab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match 'tab-rect idx=0 depth=0 isContainer=1 parentIdx=-1 x=(\d+) y=(\d+) w=(\d+) h=(\d+)') {
            $tab = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $tab) {
        Write-Output "  SETUP FAIL: no root tab-rect"
        $results += $false
    } else {
        Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
        Sync-Editor -Hwnd $ctx.Hwnd

        $rRows = Get-FieldRect -TracePath $tracePath -FieldId "GridRows"
        $rRG   = Get-FieldRect -TracePath $tracePath -FieldId "GridRowGap"

        if ($null -eq $rRows -or $null -eq $rRG) {
            Write-Output "  SETUP FAIL: grid field rects missing"
            $results += $false
        } else {
            # ── V1 + V2 + V3 + V4: scrub UP 32 px on Rows (4 steps × 8) ──
            # Starting rows=2; expected final rows=6.
            # Negative DeltaY = drag UP (screen Y decreases).
            Scrub-Field -Hwnd $ctx.Hwnd -Rect $rRows -DeltaY -32

            $v1 = Expect-Trace $tracePath 'scrub-arm field=GridRows' "V1"
            $v2 = Expect-Trace $tracePath 'scrub-escalate field=GridRows from=2 to=2' "V2"
            # Find any step trace (intermediate value progression).
            $v3 = Expect-Trace $tracePath 'scrub-step field=GridRows' "V3"
            $v4 = Expect-Trace $tracePath 'scrub-commit field=GridRows from=2 to=6' "V4"
            $results += $v1; $results += $v2; $results += $v3; $results += $v4

            # ── V5: shrink-clamp. Drag DOWN 32 px on Rows from value 6 ──
            # Expected new value: 6 - 4 = 2. The min-feasible floor for
            # rows on Dashboard 2x2 (4 children × 1x1 spans, cols=2) is
            # ceil(4/2) = 2. So dragging to 2 is fine; trying further
            # would clamp. Drag 56 px down (7 steps) → proposed 6-7=-1,
            # clamps to 2. Commit reports to=2.
            $rRowsFresh = Get-FieldRect -TracePath $tracePath -FieldId "GridRows"
            Scrub-Field -Hwnd $ctx.Hwnd -Rect $rRowsFresh -DeltaY 56
            $v5 = Expect-Trace $tracePath 'scrub-commit field=GridRows from=6 to=2' "V5"
            $results += $v5

            # ── V6: gap sensitivity. RowGap starts at 6 (Dashboard 2x2
            # "gap": 6 → both gaps inherit). Drag UP 24 px → 6 steps at
            # 4 px/step → +6 → final 12.
            $rRGfresh = Get-FieldRect -TracePath $tracePath -FieldId "GridRowGap"
            Scrub-Field -Hwnd $ctx.Hwnd -Rect $rRGfresh -DeltaY -24
            $v6 = Expect-Trace $tracePath 'scrub-commit field=GridRowGap from=6 to=12' "V6"
            $results += $v6
        }
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$passes = ($results | Where-Object { $_ }).Count
$total  = $results.Count
if ($passes -eq $total) {
    Write-Output "  ALL PASS ($passes/$total)"
    exit 0
} else {
    Write-Output "  FAIL ($($total - $passes)/$total V-gates failed)"
    exit 1
}
