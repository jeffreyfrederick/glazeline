# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — dock_content_edit.
#
# Covers the c2 manual 11-item smoke list items 1 + 3 (partial) + 4: dblclk-to-open
# lifecycle, WM_CHAR forward path, OK pill close, reopen-with-clean-state. The "edit
# visible in dock" item 2 and strict "content.scl mtime changed" item 3 assertions are left
# to the manual gate — the content-panel walk requires a body-focus click on a specific
# text element's bodyRect, whose coords are slide-content-dependent (not deterministic from
# the trace), so a fragile coord-click here would be a false signal more often than a real
# one. Instead this scenario gates the dock-lifecycle robustness: open + WM_CHAR forward
# without crash + OK close + reopen clean.
#
# V-GATES:
#   V1 = Discovery click locks 'main' coord (Profile 3 row layout).
#   V2 = Dblclk → dock title 'Edit content — main' (provable-hit).
#   V3 = Type a string into the dock HWND. Process + dock both alive after each char
#        (WM_CHAR forward path doesn't crash on swallow-without-focus;s event-driven
#        repaint rule covers the invalidation).
#   V4 = Enter (OK) closes the dock; Wait-DockClosed returns true. onApply
#        (ContentPanel_CommitEdits) is a no-op when not dirty — covers the Path C OK
#        lifecycle.
#   V5 = Second dblclk reopens the dock with the same title — no residual state from the
#        first cycle, no stuck attachment. Item-4-shape coverage at the lifecycle level.
#   V6 = Enter again closes cleanly; process alive at end.
#
# PROFILE: Profile 3 (binds content.scl's customer_view zone).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "dock_content_edit"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath

$results = @()
try {
    # ── V1: discovery ─────────────────────────────────────────────────
    $coord = Discover-CanvasLeaf -MainHwnd $ctx.Hwnd -TracePath $tracePath -ZoneName "main"
    $v1 = $null -ne $coord
    if ($v1) { Write-Host ("  V1 PASS  discovered 'main' at ({0},{1})" -f $coord.X, $coord.Y) }
    else     { Write-Host "  V1 FAIL  discovery couldn't select 'main'" }
    $results += $v1
    if (-not $v1) { throw "V1 INFRA" }

    # ── V2: dblclk opens dock with right title ───────────────────────
    DblClick-At -Hwnd $ctx.Hwnd -X $coord.X -Y $coord.Y
    $dockHwnd = Wait-DockOpen -TimeoutMs 3000
    if ($dockHwnd -eq [IntPtr]::Zero) { throw "V2 INFRA — dock never opened" }
    $title = Get-DockTitle -Hwnd $dockHwnd
    $v2 = $title -match "Edit content . main"
    if ($v2) { Write-Host ("  V2 PASS  dock title='{0}'" -f $title) }
    else     { Write-Host ("  V2 FAIL  dock title='{0}'" -f $title) }
    $results += $v2

    # ── V3: WM_CHAR forward path doesn't crash ───────────────────────
    # Type into the DOCK HWND (main is owner-modal-disabled).
    Type-Text -Hwnd $dockHwnd -Text "abcXY"
    Start-Sleep -Milliseconds 300
    $v3 = (-not $ctx.Process.HasExited) -and `
          ([SmokeP]::FindWindowW("GlazelineDock", [NullString]::Value) -ne [IntPtr]::Zero)
    if ($v3) { Write-Host "  V3 PASS  process + dock alive after WM_CHAR forwards" }
    else     { Write-Host "  V3 FAIL  crash or dock vanished during typing" }
    $results += $v3

    # ── V4: Enter (OK) closes ────────────────────────────────────────
    Press-Key -Hwnd $dockHwnd -Vk $VK_RETURN
    $closed1 = Wait-DockClosed -TimeoutMs 3000
    $v4 = $closed1
    if ($v4) { Write-Host "  V4 PASS  Enter (OK) closed the dock" }
    else     { Write-Host "  V4 FAIL  dock still present after Enter" }
    $results += $v4

    # ── V5: re-open via dblclk, no residual state ────────────────────
    DblClick-At -Hwnd $ctx.Hwnd -X $coord.X -Y $coord.Y
    $dockHwnd2 = Wait-DockOpen -TimeoutMs 3000
    if ($dockHwnd2 -eq [IntPtr]::Zero) { throw "V5 INFRA — dock didn't reopen" }
    $title2 = Get-DockTitle -Hwnd $dockHwnd2
    $v5 = $title2 -match "Edit content . main"
    if ($v5) { Write-Host ("  V5 PASS  reopened dock title='{0}'" -f $title2) }
    else     { Write-Host ("  V5 FAIL  reopened dock title='{0}'" -f $title2) }
    $results += $v5

    # ── V6: final OK close + process alive ───────────────────────────
    Press-Key -Hwnd $dockHwnd2 -Vk $VK_RETURN
    $closed2 = Wait-DockClosed -TimeoutMs 3000
    $alive   = -not $ctx.Process.HasExited
    $v6 = $closed2 -and $alive
    if ($v6) { Write-Host "  V6 PASS  second Enter closed dock; process alive" }
    else     { Write-Host ("  V6 FAIL  closed2={0} alive={1}" -f $closed2, $alive) }
    $results += $v6
}
finally {
    Stop-Editor -Ctx $ctx
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    Write-Output "  Dock content-edit lifecycle GREEN (open + WM_CHAR forwards + OK + reopen)."
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
