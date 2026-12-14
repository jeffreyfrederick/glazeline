# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE -- nested-container tab-click selection.
#
# Tests the feature: clicking a container's tab label in the editor overlay selects that
# container, populating g_editorSelectIdx with the container's debugRects index.
# Specifically targets NESTED containers, which previously could only be reached via
# keyboard (']'/'['); their bodies are occluded by child leaves so canvas body-click loses
# the depth race to a leaf every time.
#
# Profile: "Nested Sidebar + Dashboard"
# (tests/fixtures/data/profiles/nested-sidebar-dashboard.json). Baseline:
#   debug 0: container row    d=0 parent=-1  (root)
#   debug 1: container column d=1 parent=0   ← target (nested column)
#   debug 5: container grid   d=1 parent=0   ← alt target (nested grid)
# Both nested containers are leaf-occluded — body click resolves to a child leaf, not the
# container itself.
#
# V-GATE PLAN (trace-only via GLAZELINE_HOVER_TRACE):
#   V1: A tab-rect emit exists for debug 1 (nested column container) with isContainer=1 +
#       parentIdx=0. Confirms RenderEditorRectTabs publishes hit rects for nested
#       containers (not just root).
#   V2: After clicking at the center of that tab-rect, a tab-select emit fires with idx=1,
#       isContainer=1, parentIdx=0. Confirms the LBDOWN handler routes the click through
#       Editor_TryGetTabHit and mutates g_editorSelectIdx to the nested container's idx.
#   (V3 deferred — leaf-body-click and keyboard cycling are both
#    code paths NOT modified by this slice, so a regression in either
#    would surface as a totally separate symptom; the interactive
#    spot-check covers them. The keyboard cycling path notably emits
#    no trace today, so a programmatic V3 would require new emits
#    out of scope for this slice.)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "nested_container_tab_select"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

# Tab emits ride the HOVER trace channel. The shared Boot-Editor helper
# only sets GLAZELINE_INSPECTOR_TRACE; turn HOVER on here so the new
# tab-rect / tab-select lines land in the trace file (GLAZELINE_TRACE_LOG
# is shared across all editor trace channels).
$env:GLAZELINE_HOVER_TRACE = "1"

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath

$results = @()

try {
    # Let the overlay render at least one frame so tab-rect emits are
    # in the trace before the V1 lookup. Boot-Editor's settle includes
    # a 700 ms wait; an extra hundred ms covers initial render variance.
    Start-Sleep -Milliseconds 200

    # ─── V1: tab-rect emit for nested column (idx 1) ───────────────
    # Latest emit; pattern captures x/y/w/h.
    $tabPat = 'tab-rect idx=1 depth=\d+ isContainer=1 parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $latestTab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat) {
            $latestTab = @{
                X = [int]$Matches[1]
                Y = [int]$Matches[2]
                W = [int]$Matches[3]
                H = [int]$Matches[4]
            }
        }
    }
    if ($null -eq $latestTab) {
        Write-Host "  V1 FAIL  no tab-rect emit for nested column (idx 1)"
        $results += $false
    } else {
        Write-Host "  V1 PASS  tab-rect idx=1 emitted (x=$($latestTab.X) y=$($latestTab.Y) w=$($latestTab.W) h=$($latestTab.H))"
        $results += $true
    }

    # ─── V2: click the tab → tab-select emit with idx=1 ────────────
    if ($null -ne $latestTab) {
        $clickX = $latestTab.X + [int]($latestTab.W / 2)
        $clickY = $latestTab.Y + [int]($latestTab.H / 2)
        Click-At -Hwnd $ctx.Hwnd -X $clickX -Y $clickY
        Start-Sleep -Milliseconds 300
        $v2_ok = Expect-Trace $tracePath `
            'tab-select idx=1 prev=-?\d+ depth=\d+ isContainer=1 parentIdx=0' "V2"
        $results += $v2_ok
    } else {
        $results += $false
    }

    # V3 deferred — keyboard cycling and leaf-body-click are unchanged code paths;
    # programmatic gates would need new trace emits beyond this slice's scope. Interactive
    # spot-check covers them.
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
}

# ── Summary ────────────────────────────────────────────────────────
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
