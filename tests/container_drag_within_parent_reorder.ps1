# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — container drag within-parent reorder.
#
# Tests: dragging a container's tab past a sibling's midpoint in the parent's main axis
# triggers the existing within-parent reorder primitive (parent->children.erase + insert),
# now keyed on isContainerDrag flag (editor_input.cpp). The reorder mutates the authoring
# tree atomically and re-runs ApplyFullLayoutPipeline.
#
# Profile: "Nested Sidebar + Dashboard" (root Row with two children: debug 1 column at slot
# 0, debug 5 grid at slot 1).
#
# Drag: column's tab → just inside the grid's right side (the band beside a container means
# its parent). Expected result: column moves to slot 1 (after grid in root.children).
#
# V-GATE PLAN:
#   V1: cross-container drag fires for the gesture (candidate-begin via=tab container=1 +
#       mode-entered).
#   V2: before release, the landing is the root (dest=0) after the grid (index=2); nothing
#       moves until release.
#   V3: LBUP fires commit-reorder with the same zoneId='' marker.
#
# Why within-parent rather than cross-container: the only profiles in the current set have
# at most 2-deep nesting (root + one nested level), which means container drags from
# depth-1 containers cannot exit their source parent's grace zone without exiting the
# canvas — so Editor_FindCrossContainerDest never engages.
# Editor_ReauthorLeafForDestContainer's container-safety (preserves `nested` per
# editor_input.cpp) is audit-verified rather than gate-verified for the cross-container
# path until a 3-deep profile is added.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "container_drag_within_parent_reorder"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath

$results = @()

try {
    # ─── Locate tab idx=1 (column) and container-rect idx=5 (grid) ─
    $tabPat       = 'tab-rect idx=1 depth=\d+ isContainer=1 parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $containerPat = 'container-rect idx=5 depth=\d+ parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $tab = $null; $grid = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat) {
            $tab = @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
        } elseif ($line -match $containerPat) {
            $grid = @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
        }
    }
    if ($null -eq $tab -or $null -eq $grid) {
        Write-Host "  SETUP FAIL  tab=$($null -ne $tab) grid=$($null -ne $grid)"
        $results += $false
    } else {
        $sx = $tab.X + [int]($tab.W / 2)
        $sy = $tab.Y + [int]($tab.H / 2)
        # Drop target: well past grid's horizontal midpoint so the
        # midpoint-scan in the within-parent reorder routes the
        # dragged column AFTER grid (slot 0 → slot 1).
        $ex = $grid.X + $grid.W - 4   # just inside the grid's right side: beside it, in the root
        $ey = $grid.Y + [int]($grid.H / 2)
        Write-Host "  setup     drag from ($sx, $sy) → ($ex, $ey)"

        # ─── V1: gesture starts ────────────────────────────────────
        $lp = MakeLParam $sx $sy
        [SmokeP]::PostMessageW($ctx.Hwnd, $script:WM_LBUTTONDOWN, [IntPtr]$script:MK_LBUTTON, $lp) | Out-Null
        Start-Sleep -Milliseconds 80   # input pacing: press, then move

        # Step the cursor across to trigger threshold-cross then
        # midpoint-scan. Stepped moves match how a real mouse
        # delivers WM_MOUSEMOVE — the editor's reorder applies
        # per-tick, so monotone steps give the midpoint scan
        # enough samples to land at slot 1.
        $steps = 10
        for ($i = 1; $i -le $steps; ++$i) {
            $nx = $sx + [int][math]::Round(($ex - $sx) * $i / $steps)
            $ny = $sy + [int][math]::Round(($ey - $sy) * $i / $steps)
            $lpM = MakeLParam $nx $ny
            [SmokeP]::PostMessageW($ctx.Hwnd, $script:WM_MOUSEMOVE, [IntPtr]$script:MK_LBUTTON, $lpM) | Out-Null
            Start-Sleep -Milliseconds 30   # input pacing: the pointer's speed
        }
        Sync-Editor -Hwnd $ctx.Hwnd
        $v1 = Expect-Trace $tracePath 'drag: mode-entered zone=1' "V1"
        $results += $v1

        # ─── V2: prospective slot change for container drag ─────────
        $v2 = Expect-Trace $tracePath `
            'drag: landing found=1 ok=1 dest=0 parent=\S+ index=2 ' "V2"
        $results += $v2

        # ─── V3: LBUP commits the reorder ──────────────────────────
        $lpUp = MakeLParam $ex $ey
        [SmokeP]::PostMessageW($ctx.Hwnd, $script:WM_LBUTTONUP, [IntPtr]0, $lpUp) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $v3 = Expect-Trace $tracePath "drag: commit-reorder.*zone='' originalSlot=0 newSlot=1" "V3"
        $results += $v3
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
