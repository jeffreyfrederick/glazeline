# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — dock_content_cancel.
#
# Covers the c2 manual 11-item smoke list items 5 + 10 — Cancel / Esc / X / WM_CLOSE all
# route through the same Rollback + Close path. The strict "canvas reverts immediately"
# visual assertion (item 5) belongs to the manual gate (motion judgment); this scenario
# gates that all three programmatic close paths fire cleanly and dock + process stay
# healthy across them.
#
# Three cycles, three close mechanisms:
#   cycle 1 — Esc key (dock WM_KEYDOWN VK_ESCAPE handler)
#   cycle 2 — WM_CLOSE post (matches the X-button click path)
#   cycle 3 — Esc again, after the WM_CLOSE cycle, to confirm
#             the state machinery survives a non-keyboard close
#
# Each cycle: open via dblclk → type a few chars → close via the cycle's mechanism → assert
# dock destroyed + process alive + main re-enabled (owner-modal pause lifted by
# DockOnCloseComplete).
#
# V-GATES (3 cycles × 3 sub-asserts = 9 V-gates):
#   V1-V3 = cycle-1 (Esc): dock opens / closes after Esc / main re-enabled
#   V4-V6 = cycle-2 (WM_CLOSE): same shape via WM_CLOSE
#   V7-V9 = cycle-3 (Esc after WM_CLOSE): same shape, confirms
#           the post-WM_CLOSE state is reusable
#
# PROFILE: Profile 3.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "dock_content_cancel"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$WM_CLOSE     = 0x0010

$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath

$results = @()

function Run-CloseCycle {
    param(
        [int]$CycleNum,
        [string]$Label,
        [scriptblock]$CloseAction,
        [hashtable]$Coord,
        [int]$VBase
    )
    DblClick-At -Hwnd $ctx.Hwnd -X $Coord.X -Y $Coord.Y
    $dockHwnd = Wait-DockOpen -TimeoutMs 3000
    $opened = $dockHwnd -ne [IntPtr]::Zero
    if ($opened) { Write-Host ("  V{0} PASS  cycle-{1} ({2}): dock opened" -f $VBase, $CycleNum, $Label) }
    else         { Write-Host ("  V{0} FAIL  cycle-{1} ({2}): dock didn't open" -f $VBase, $CycleNum, $Label) }
    $script:results += $opened
    if (-not $opened) { return }

    Type-Text -Hwnd $dockHwnd -Text "xyz"
    Start-Sleep -Milliseconds 200

    & $CloseAction $dockHwnd
    $closed = Wait-DockClosed -TimeoutMs 3000
    if ($closed) { Write-Host ("  V{0} PASS  cycle-{1} ({2}): dock closed" -f ($VBase + 1), $CycleNum, $Label) }
    else         { Write-Host ("  V{0} FAIL  cycle-{1} ({2}): dock didn't close" -f ($VBase + 1), $CycleNum, $Label) }
    $script:results += $closed

    Start-Sleep -Milliseconds 200
    $mainOK = [SmokeP]::IsWindowEnabled($ctx.Hwnd) -and (-not $ctx.Process.HasExited)
    if ($mainOK) { Write-Host ("  V{0} PASS  cycle-{1} ({2}): main re-enabled + alive" -f ($VBase + 2), $CycleNum, $Label) }
    else         { Write-Host ("  V{0} FAIL  cycle-{1} ({2}): main still disabled or process exited" -f ($VBase + 2), $CycleNum, $Label) }
    $script:results += $mainOK
}

try {
    # discovery (no V-gate — INFRA only)
    $coord = Discover-CanvasLeaf -MainHwnd $ctx.Hwnd -TracePath $tracePath -ZoneName "main"
    if ($null -eq $coord) { throw "INFRA — discovery couldn't select 'main' for cancel cycles" }
    Write-Host ("  discovery locked 'main' at ({0},{1})" -f $coord.X, $coord.Y)

    # ── cycle 1: Esc ─────────────────────────────────────────────────
    Run-CloseCycle -CycleNum 1 -Label "Esc" -Coord $coord -VBase 1 -CloseAction {
        param($Hwnd)
        Press-Key -Hwnd $Hwnd -Vk $VK_ESCAPE
    }

    # ── cycle 2: WM_CLOSE post (X-button click equivalent) ──────────
    Run-CloseCycle -CycleNum 2 -Label "WM_CLOSE" -Coord $coord -VBase 4 -CloseAction {
        param($Hwnd)
        [SmokeP]::PostMessageW($Hwnd, $WM_CLOSE, [IntPtr]0, [IntPtr]0) | Out-Null
    }

    # ── cycle 3: Esc again, confirms post-WM_CLOSE state reusable ──
    Run-CloseCycle -CycleNum 3 -Label "Esc-after-WM_CLOSE" -Coord $coord -VBase 7 -CloseAction {
        param($Hwnd)
        Press-Key -Hwnd $Hwnd -Vk $VK_ESCAPE
    }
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
    Write-Output "  Dock cancel/close-path GREEN across Esc + WM_CLOSE + post-WM_CLOSE Esc."
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
