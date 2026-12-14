# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — dock_state_isolation.
#
# Covers the c2 manual 11-item smoke list items 6 (empty-dock Ctrl+Shift+D), 7 (undo/redo
# doesn't crash), and 9 (zone A close → zone B open shows B's content with no A residue).
# Three independent V-clusters; the file groups them because they all exercise the
# dock-state-machinery's isolation guarantees that the c2 design's two-phase close +
# detach-on-close was meant to enforce.
#
# CLUSTER A — empty dock (no Attach):
#   Ctrl+Shift+D opens the dock without an Attach (the harness
#   keybind at main.cpp). Enter (OK) closes cleanly — onApply
#   is unset on the empty dock so it's a no-op, the close path
#   is the bare Editor_DockWindow_Close lifecycle. The Esc-on-
#   empty-dock case is redundantly covered by dock_open_close.ps1
#   (V4 there); we don't re-test it via Ctrl+Shift+D-reopen here
#   because rapid repeated SendInput foreground transitions race
#   the post-WM_DESTROY foreground reshuffle on Win10+ (the
#   second Send-KeyCombo's foreground acquisition flakes ~30% of
#   the time even with a 600ms settle; covered case isn't worth
#   the noise budget).
#
# CLUSTER B — undo/redo doesn't crash:
#   Open the dock via dblclk, send a few WM_CHAR forwards, then
#   Ctrl+Z + Ctrl+Y twice each. Process + dock alive at each step.
#   The "undo actually reverted the text" assertion is a manual-
#   gate visual judgment; this gate is crash-survival only.
#
# CLUSTER C — A → B isolation:
#   Discover 'main' and 'alerts' coords. Dblclk main → assert
#   title contains 'main' → Esc. Dblclk alerts → assert title
#   contains 'alerts' (NOT 'main' — proves no residual attachment
#   from the prior cycle). Esc.
#
# V-GATES (2 + 5 + 4 = 11):
#   V1-V2 = cluster A (empty dock: open + Enter close)
#   V3-V7 = cluster B (attached open, type, Ctrl+Z, Ctrl+Y, close)
#   V8-V11 = cluster C (main title, main close, alerts title,
#                       alerts close — no A residue)
#
# PROFILE: Profile 3.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "dock_state_isolation"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath

$results = @()
try {
    # ════════════════════════════════════════════════════════════════
    # CLUSTER A — empty dock via Ctrl+Shift+D (no Attach)
    # ════════════════════════════════════════════════════════════════
    Send-KeyCombo -Hwnd $ctx.Hwnd -Modifiers @($VK_CONTROL, $VK_SHIFT) -Vk $VK_D
    $dockA = Wait-DockOpen -TimeoutMs 3000
    $v1 = $dockA -ne [IntPtr]::Zero
    if ($v1) { Write-Host "  V1 PASS  empty dock opened (Ctrl+Shift+D, no Attach)" }
    else     { Write-Host "  V1 FAIL  empty dock didn't open" }
    $results += $v1
    if ($v1) {
        Press-Key -Hwnd $dockA -Vk $VK_RETURN
        $closedA1 = Wait-DockClosed -TimeoutMs 3000
        $v2 = $closedA1
        if ($v2) { Write-Host "  V2 PASS  Enter closed empty dock (no onApply wired = no-op)" }
        else     { Write-Host "  V2 FAIL  Enter didn't close empty dock" }
        $results += $v2
    } else {
        $results += $false
    }
    # Settle before any subsequent dblclk-on-canvas. The post-
    # WM_DESTROY foreground reshuffle (the same effect that made
    # the dropped V3 reopen flake) can also briefly disrupt
    # PostMessage delivery to main; a 600ms wait is empirically
    # enough to clear it.
    Start-Sleep -Milliseconds 600

    # ════════════════════════════════════════════════════════════════
    # CLUSTER B — undo/redo doesn't crash
    # ════════════════════════════════════════════════════════════════
    $coordMain = Discover-CanvasLeaf -MainHwnd $ctx.Hwnd -TracePath $tracePath -ZoneName "main"
    if ($null -eq $coordMain) { throw "CLUSTER B INFRA — 'main' discovery failed" }
    DblClick-At -Hwnd $ctx.Hwnd -X $coordMain.X -Y $coordMain.Y
    $dockB = Wait-DockOpen -TimeoutMs 3000
    $v3 = $dockB -ne [IntPtr]::Zero
    if ($v3) { Write-Host "  V3 PASS  attached dock opened for undo/redo cluster" }
    else     { Write-Host "  V3 FAIL  attached dock didn't open" }
    $results += $v3

    if ($v3) {
        Type-Text -Hwnd $dockB -Text "abc"
        $v4 = -not $ctx.Process.HasExited
        if ($v4) { Write-Host "  V4 PASS  process alive after WM_CHAR forwards" } else { Write-Host "  V4 FAIL  crash on typing" }
        $results += $v4

        Send-KeyCombo -Hwnd $dockB -Modifiers @($VK_CONTROL) -Vk 0x5A   # 'Z'
        Start-Sleep -Milliseconds 200
        $v5 = (-not $ctx.Process.HasExited) -and `
              ([SmokeP]::FindWindowW("GlazelineDock", [NullString]::Value) -ne [IntPtr]::Zero)
        if ($v5) { Write-Host "  V5 PASS  Ctrl+Z survived" } else { Write-Host "  V5 FAIL  Ctrl+Z crashed or dock vanished" }
        $results += $v5

        Send-KeyCombo -Hwnd $dockB -Modifiers @($VK_CONTROL) -Vk 0x59   # 'Y'
        Start-Sleep -Milliseconds 200
        $v6 = (-not $ctx.Process.HasExited) -and `
              ([SmokeP]::FindWindowW("GlazelineDock", [NullString]::Value) -ne [IntPtr]::Zero)
        if ($v6) { Write-Host "  V6 PASS  Ctrl+Y survived" } else { Write-Host "  V6 FAIL  Ctrl+Y crashed or dock vanished" }
        $results += $v6

        Press-Key -Hwnd $dockB -Vk $VK_ESCAPE
        $closedB = Wait-DockClosed -TimeoutMs 3000
        $v7 = $closedB -and (-not $ctx.Process.HasExited)
        if ($v7) { Write-Host "  V7 PASS  cluster-B dock closed clean; process alive" } else { Write-Host "  V7 FAIL  cluster-B close path broken" }
        $results += $v7
    } else {
        $results += $false; $results += $false; $results += $false; $results += $false
    }

    # ════════════════════════════════════════════════════════════════
    # CLUSTER C — A → B isolation (main → alerts, no residual)
    # ════════════════════════════════════════════════════════════════
    # Re-discover (main coord already known; alerts is on the left
    # of Profile 3's row — widen the x band to cover the narrow
    # 192-px alerts cell that the default discovery grid skips).
    $coordAlerts = Discover-CanvasLeaf -MainHwnd $ctx.Hwnd -TracePath $tracePath -ZoneName "alerts" `
                       -XBand @(150, 100, 200, 80, 250, 300)
    if ($null -eq $coordAlerts) { throw "CLUSTER C INFRA — 'alerts' discovery failed (Profile 3 narrow-cell coords)" }
    Write-Host ("  cluster-C: alerts at ({0},{1}); main at ({2},{3})" -f `
                $coordAlerts.X, $coordAlerts.Y, $coordMain.X, $coordMain.Y)

    DblClick-At -Hwnd $ctx.Hwnd -X $coordMain.X -Y $coordMain.Y
    $dockMain = Wait-DockOpen -TimeoutMs 3000
    $titleMain = if ($dockMain -ne [IntPtr]::Zero) { Get-DockTitle -Hwnd $dockMain } else { "" }
    $v8 = $titleMain -match "Edit content . main"
    if ($v8) { Write-Host ("  V8  PASS  cluster-C main title='{0}'" -f $titleMain) }
    else     { Write-Host ("  V8  FAIL  cluster-C main title='{0}'" -f $titleMain) }
    $results += $v8
    if ($dockMain -ne [IntPtr]::Zero) {
        Press-Key -Hwnd $dockMain -Vk $VK_ESCAPE
        $closedMain = Wait-DockClosed -TimeoutMs 3000
        $v9 = $closedMain
        if ($v9) { Write-Host "  V9  PASS  main-cycle Esc closed clean" } else { Write-Host "  V9  FAIL  main-cycle Esc didn't close" }
        $results += $v9
    } else { $results += $false }

    Start-Sleep -Milliseconds 400
    DblClick-At -Hwnd $ctx.Hwnd -X $coordAlerts.X -Y $coordAlerts.Y
    $dockAlerts = Wait-DockOpen -TimeoutMs 3000
    $titleAlerts = if ($dockAlerts -ne [IntPtr]::Zero) { Get-DockTitle -Hwnd $dockAlerts } else { "" }
    $v10 = ($titleAlerts -match "Edit content . alerts") -and ($titleAlerts -notmatch "main")
    if ($v10) { Write-Host ("  V10 PASS  cluster-C alerts title='{0}' (no 'main' residue)" -f $titleAlerts) }
    else      { Write-Host ("  V10 FAIL  cluster-C alerts title='{0}' (expected 'alerts', no 'main')" -f $titleAlerts) }
    $results += $v10
    if ($dockAlerts -ne [IntPtr]::Zero) {
        Press-Key -Hwnd $dockAlerts -Vk $VK_ESCAPE
        $closedAlerts = Wait-DockClosed -TimeoutMs 3000
        $v11 = $closedAlerts -and (-not $ctx.Process.HasExited)
        if ($v11) { Write-Host "  V11 PASS  alerts-cycle Esc closed; process alive at end" } else { Write-Host "  V11 FAIL  alerts-cycle close broken" }
        $results += $v11
    } else { $results += $false }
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
    Write-Output "  Dock state-isolation GREEN: empty-dock + undo/redo + A→B isolation."
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
