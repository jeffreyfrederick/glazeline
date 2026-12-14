# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — dock_open_close.
#
# Core dock-lifecycle gate. Drives Ctrl+Shift+D via SendInput to open the dock (PostMessage
# can't deliver because the keybind handler at main.cpp reads GetKeyState(VK_CONTROL/SHIFT)
# — see Send- KeyCombo doc-comment in _helpers.ps1 for the modifier-key hazard), waits for
# the dock HWND to appear, asserts its geometry, captures a human-review PNG, then
# Esc-closes the dock and asserts its destruction + main re-enable.
#
# DPI CAVEAT — runs on 100%-scaling primary monitor only.
#   The dock is a SEPARATE top-level HWND owned by main; if main spans
#   monitors of mixed DPI the dock may inherit a different monitor's
#   scaling, and CopyFromScreen-based captures can misalign. Same
#   caveat as _helpers.ps1:312-327; carried here because the dock's
#   second-HWND nature reopens the hazard for this scenario.
#
# V-GATES:
#   V1 = Ctrl+Shift+D opens the dock (Wait-DockOpen returns non-null within timeout).
#        Verifies SendInput → main WndProc → editor-mode-gated keybind handler →
#        Editor_DockWindow_Open → warp Start → DockOnOpenComplete fires ShowWindow at T=1.
#   V2 = Dock rect dimensions match the 720×552 default (first-run sentinel branch in
#        Editor_DockWindow_Open — settings.json is harness-seeded with profile only, so
#        dock.size==(0,0) → ComputeCenteredOverOwner default).
#   V3 = Main IS DISABLED while the dock is open (owner-modal pause:
#        Editor_DockWindow_Open's EnableWindow(main, FALSE) at the ordering step before
#        ShowWindow).
#   V4 = Esc closes the dock (Wait-DockClosed returns true within timeout). Verifies the
#        close path through dock's VK_ESCAPE handler → Editor_DockWindow_Close →
#        Editor_Warp_RequestClose → reverse animation → DockOnCloseComplete →
#        DestroyWindow.
#   V5 = Main IS RE-ENABLED after dock close (DockOnCloseComplete's EnableWindow(main,
#        TRUE) per the 3.1 close-ordering rule).
#
# Captures (HUMAN-REFERENCE; gitignored under _runs/):
#   dock_open_close.opened.png    — dock HWND post-open
#   dock_open_close.postclose.png — main HWND post-close (dock gone)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "dock_open_close"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$capDir       = Join-Path $PSScriptRoot "_runs"

# Editor-mode required (Editor_DockWindow_Open's g_editorMode gate).
# Boot-Editor sets GLAZELINE_EDITOR_MODE=1 → app boots in LayoutEdit.
$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath

$results = @()

try {
    # ── V1: open the dock via Ctrl+Shift+D ────────────────────────────
    # SendInput delivers real hardware-input through the foreground
    # window. Send-KeyCombo verifies foreground first; throws if it
    # can't acquire (caller treats as INFRA — handled below).
    try {
        Send-KeyCombo -Hwnd $ctx.Hwnd `
                      -Modifiers @($VK_CONTROL, $VK_SHIFT) `
                      -Vk $VK_D
    } catch {
        Write-Output "  V1 INFRA FAIL — $($_.Exception.Message)"
        exit 2
    }

    $dockHwnd = Wait-DockOpen -TimeoutMs 3000
    $v1 = $dockHwnd -ne [IntPtr]::Zero
    if ($v1) { Write-Host "  V1 PASS  dock HWND appeared" }
    else     { Write-Host "  V1 FAIL  dock HWND did not appear within 3s" }
    $results += $v1
    if (-not $v1) { throw "V1 setup failed — cannot proceed without dock HWND" }

    # Capture the opened dock for human reference.
    Capture-Window -Hwnd $dockHwnd -OutPath (Join-Path $capDir "$scenarioName.opened.png")

    # ── V2: dock geometry matches 720×552 default ─────────────────────
    $r = New-Object SmokeP+RECT
    [SmokeP]::GetWindowRect($dockHwnd, [ref]$r) | Out-Null
    $w = $r.Right  - $r.Left
    $h = $r.Bottom - $r.Top
    $v2 = ($w -eq 720) -and ($h -eq 552)
    if ($v2) { Write-Host "  V2 PASS  dock rect is $($w)x$($h)" }
    else     { Write-Host "  V2 FAIL  dock rect $($w)x$($h) (want 720x552)" }
    $results += $v2

    # ── V3: main is disabled (owner-modal pause) ──────────────────────
    $mainEnabledDuringDock = [SmokeP]::IsWindowEnabled($ctx.Hwnd)
    $v3 = -not $mainEnabledDuringDock
    if ($v3) { Write-Host "  V3 PASS  main disabled while dock open" }
    else     { Write-Host "  V3 FAIL  main remains enabled (owner-modal broken)" }
    $results += $v3

    # ── V4: Esc closes the dock ───────────────────────────────────────
    # PostMessage to the DOCK HWND — dock's WM_KEYDOWN handler at editor_dock_window.cpp
    # consumes VK_ESCAPE. No modifier needed, no foreground swap; dock is already the
    # active window post-open.
    Press-Key -Hwnd $dockHwnd -Vk $VK_ESCAPE

    $closed = Wait-DockClosed -TimeoutMs 3000
    if ($closed) { Write-Host "  V4 PASS  dock HWND destroyed" }
    else         { Write-Host "  V4 FAIL  dock HWND still present after 3s" }
    $results += $closed

    # Capture main post-close for human reference (verifies main's
    # pixels are back to runtime visuals, no dock occluding).
    Capture-Window -Hwnd $ctx.Hwnd -OutPath (Join-Path $capDir "$scenarioName.postclose.png")

    # ── V5: main re-enabled after dock close ──────────────────────────
    $mainEnabledPostClose = [SmokeP]::IsWindowEnabled($ctx.Hwnd)
    $v5 = $mainEnabledPostClose
    if ($v5) { Write-Host "  V5 PASS  main re-enabled after close" }
    else     { Write-Host "  V5 FAIL  main still disabled (close-ordering broken)" }
    $results += $v5
}
finally {
    Stop-Editor -Ctx $ctx
}

# ── Summary ────────────────────────────────────────────────────────────
Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) {
    Write-Output "  ERROR: no V-gates ran"
    exit 2
}
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    Write-Output "  Dock open/close lifecycle GREEN: Ctrl+Shift+D opens at"
    Write-Output "  centered 720x552, owner-modal pause engaged, Esc closes"
    Write-Output "  through DestroyWindow + main re-enable per 3.1 close-ordering."
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
