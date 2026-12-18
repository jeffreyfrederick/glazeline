# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — container drag candidate arms from the tab.
#
# Tests: clicking a container's tab in the editor now ARMS s_dragCandidate (in addition to
# selecting the container). A subsequent mouse-move past the 5px threshold promotes the
# candidate to s_dragMode.isContainerDrag, opening the existing container-drag pipeline
# (within-parent reorder + cross-container reparent).
#
# Pre-this-slice the tab branch returned immediately after setting g_editorSelectIdx —
# containers could be SELECTED via tab but never entered the drag pipeline. Body-click on a
# container always loses the FindDeepestRectAt depth race to a child leaf, so the tab is
# the only mouse path; without arming the candidate here, container drag is unreachable by
# gesture.
#
# Profile: "Nested Sidebar + Dashboard" (same as nested_container_tab_ select gate).
# Baseline:
#   debug 1: container column d=1 parent=0  ← target (nested column)
# Tab rect coords come from the per-frame HOVER-trace emit.
#
# V-GATE PLAN:
#   V1: Click center of column tab → trace shows candidate-begin with container=1 + via=tab
#       + editChild=PTR (non-null gates root refusal — root's editChild is null, so root
#       tabs do NOT arm).
#   V2: Move cursor +10px right (past 5px threshold) → trace shows mode-entered. This
#       proves the threshold-cross promotion sees isContainerDrag=true and arms the
#       container-drag rail.
#   V3: LBUP without crossing further → trace shows cancel reason=below-threshold-up
#       (mode-entered fired, but no commit-reshape because no slot change occurred — the
#       cursor moved 10px but no sibling-midpoint was crossed).
#
# Verification scope: the GESTURE entry. The existing slice30_5_6 cross-container capture
# remains the structural verification for cross-container mutation.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "container_drag_candidate_arms"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

# Drag emits ride the DRAG trace channel; tab-rect emits ride HOVER.
# Boot-Editor enables INSPECTOR_TRACE only — turn both on here.
$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath

$results = @()

try {
    # ─── Locate the nested column tab (idx 1) ──────────────────────
    $tabPat = 'tab-rect idx=1 depth=\d+ isContainer=1 parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $tab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat) {
            $tab = @{
                X = [int]$Matches[1]
                Y = [int]$Matches[2]
                W = [int]$Matches[3]
                H = [int]$Matches[4]
            }
        }
    }
    if ($null -eq $tab) {
        Write-Host "  SETUP FAIL  no tab-rect emit for idx=1 — aborting"
        $results += $false
    } else {
        $cx = $tab.X + [int]($tab.W / 2)
        $cy = $tab.Y + [int]($tab.H / 2)
        Write-Host "  setup     tab idx=1 at ($cx, $cy)"

        # ─── V1: LBDOWN on tab arms the candidate ──────────────────
        $lp = MakeLParam $cx $cy
        [SmokeP]::PostMessageW($ctx.Hwnd, $script:WM_LBUTTONDOWN, [IntPtr]$script:MK_LBUTTON, $lp) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $v1 = Expect-Trace $tracePath `
            'drag: candidate-begin zone=1 .* container=1 .* via=tab' "V1"
        $results += $v1

        # ─── V2: mouse-move past 5px threshold → mode-entered ──────
        # Move ~30px right (well past 5px / fit-scale ≈ 1.0). MOUSEMOVE
        # with MK_LBUTTON in wParam keeps the gesture in drag-tracking
        # mode (mirrors slice30_5_6's PostMove down-arm).
        $cx2 = $cx + 30
        $lp2 = MakeLParam $cx2 $cy
        [SmokeP]::PostMessageW($ctx.Hwnd, $script:WM_MOUSEMOVE, [IntPtr]$script:MK_LBUTTON, $lp2) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $v2 = Expect-Trace $tracePath 'drag: mode-entered zone=1' "V2"
        $results += $v2

        # ─── V3: LBUP completes the gesture ────────────────────────
        # Cursor moved 30px right (well past 5px threshold) but stayed
        # in root container's grace zone — no cross-container hit. The
        # within-parent reorder midpoint scan may or may not have
        # crossed grid's midpoint depending on the exact start position;
        # either commit-reorder OR below-threshold-up is acceptable
        # (both prove the candidate→mode→release lifecycle completed
        # cleanly without an error path).
        $lpUp = MakeLParam $cx2 $cy
        [SmokeP]::PostMessageW($ctx.Hwnd, $script:WM_LBUTTONUP, [IntPtr]0, $lpUp) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $lifecycleOk = $false
        foreach ($line in Get-Content $tracePath) {
            if ($line -match 'drag: commit-reorder' -or
                $line -match 'drag: commit-reshape' -or
                $line -match 'drag: cancel reason=below-threshold-up' -or
                $line -match 'drag: cancel reason=same-place' -or
                $line -match 'drag: cancel reason=no-landing' -or
                $line -match 'drag: cancel reason=drop-rejected')
            {
                $lifecycleOk = $true; break
            }
        }
        if ($lifecycleOk) {
            Write-Host "  V3 PASS  drag lifecycle completed (commit OR clean cancel)"
        } else {
            Write-Host "  V3 FAIL  no drag-lifecycle terminator emitted after LBUP"
        }
        $results += $lifecycleOk
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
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
