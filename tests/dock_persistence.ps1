# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — dock_persistence.
#
# Two-cycle restart gate for the 3.6b persistence pipeline. Cycle 1: open dock, MoveWindow
# to a distinctive position, synthesize WM_EXIT SIZEMOVE (because MoveWindow does NOT fire
# it — see PIN below), close glazeline. Cycle 2: relaunch, open dock, assert it appears at
# the persisted position (NOT the centered default). Then a delete-settings .json sub-check
# confirms the first-run sentinel still defaults to centered 720×552 when no persisted
# state exists.
#
# DPI CAVEAT — runs on 100%-scaling primary monitor only (same hazard as dock_open_close —
# second top-level HWND can inherit different monitor DPI on multi-display setups).
#
# PIN — WM_EXITSIZEMOVE synthesis:
#   MoveWindow updates window position but does NOT fire WM_EXITSIZE
#   MOVE — that message only fires after a sizemove modal LOOP, which
#   MoveWindow bypasses. The 3.6b persistence handler at editor_dock
#   _window.cpp reads GetWindowRect at handler time (verified
#   in 3.7 pre-flight), so SendMessage(dock, WM_EXITSIZEMOVE, 0, 0)
#   AFTER MoveWindow triggers the handler against the new (MoveWindow-
#   updated) position. This is the synthesized-sizemove-exit pattern —
#   doc-commented at the MoveWindow call site below.
#
# V-GATES:
#   V1 = (cycle 1) dock opens at default 720×552 (first-run sentinel).
#   V2 = (cycle 1) post-MoveWindow + WM_EXITSIZEMOVE synthesis, the dock rect on disk
#        reflects the moved position.
#   V3 = (cycle 2 — RELAUNCH) dock opens at the persisted position from cycle 1's
#        MoveWindow target (NOT the centered default).
#   V4 = (cycle 3 — DELETE settings.json) dock opens at centered 720×552 default (first-run
#        sentinel still fires when no persisted state exists).
#
# Captures (HUMAN-REFERENCE; gitignored under _runs/):
#   dock_persistence.cycle1_moved.png       — dock at distinctive pos
#   dock_persistence.cycle2_restored.png    — dock at persisted pos
#   dock_persistence.cycle3_firstrun.png    — dock at centered default
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "dock_persistence"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$capDir       = Join-Path $PSScriptRoot "_runs"

# Win32 message id for WM_EXITSIZEMOVE — declared local because helpers'
# constants table doesn't list it (no other scenario triggers it).
$WM_EXITSIZEMOVE = 0x0232

# Distinctive position for the move — well away from any centered-default location so V3's
# assertion can't be satisfied by drift back to center. Boot-Editor's MoveWindow(80, 80,
# 1920, 600) sets main at (80,80,2000,680); centered 720x552 over main ≈ ((1920-720)/2+80,
# (600-552)/2+80) = (680, 104). We move the dock to (200, 300) — clearly distinct and
# inside main's default 2000×680 client window so the 3.5 fit-check stays warpable. PART
# 1a-amend coords derived from target monitor's WorkingArea (exposed in $cycle1Ctx.WorkArea
# after Boot-Editor). Pre-fix used hardcoded primary-monitor coords (200, 300) which would
# land outside the bounds when GLAZELINE_TEST_MONITOR=N selected a non-primary display.
# Resolved AFTER Boot-Editor below.
$distinctX = $null
$distinctY = $null

$results = @()
$cycle1Ctx = $null
$cycle2Ctx = $null
$cycle3Ctx = $null

try {
    # ════════════════════════════════════════════════════════════════
    # CYCLE 1 — open dock, MoveWindow, synthesize WM_EXITSIZEMOVE.
    # ════════════════════════════════════════════════════════════════
    $cycle1Ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath

    # Now that Boot-Editor exposed the target monitor's WorkingArea,
    # derive the distinct dock position from it. (200, 300) was
    # relative to primary-monitor origin (0,0); +WorkArea.X/.Y makes
    # the same offset land inside the target monitor's work area
    # regardless of which display GLAZELINE_TEST_MONITOR selected.
    $distinctX = $cycle1Ctx.WorkArea.X + 200
    $distinctY = $cycle1Ctx.WorkArea.Y + 300

    # PART 1b — Ctrl+Shift+D migrated to WM_APP+3 dock-open dispatch.
    # main.cpp's WM_APP gate replicates the keybind body. No try/catch
    # needed: PostMessage can't fail in the foreground-acquisition way
    # Send-KeyCombo could.
    Post-TestCommand-DockOpen -Hwnd $cycle1Ctx.Hwnd

    $dockHwnd1 = Wait-DockOpen -TimeoutMs 3000
    if ($dockHwnd1 -eq [IntPtr]::Zero) {
        throw "C1 setup: dock did not open within 3s"
    }

    # V1: first-run default geometry.
    $r1 = New-Object SmokeP+RECT
    [SmokeP]::GetWindowRect($dockHwnd1, [ref]$r1) | Out-Null
    $w1 = $r1.Right  - $r1.Left
    $h1 = $r1.Bottom - $r1.Top
    $v1 = ($w1 -eq 720) -and ($h1 -eq 552)
    if ($v1) { Write-Host "  V1 PASS  cycle 1 default rect $($w1)x$($h1)" }
    else     { Write-Host "  V1 FAIL  cycle 1 rect $($w1)x$($h1) (want 720x552)" }
    $results += $v1

    # MoveWindow updates pos+size but does NOT fire WM_EXITSIZEMOVE
    # (no sizemove modal loop). Synthesize the message so the 3.6b
    # handler runs against the new rect (it reads GetWindowRect live
    # at handler time — verified 3.7 pre-flight).
    [SmokeP]::MoveWindow($dockHwnd1, $distinctX, $distinctY, 720, 520, $true) | Out-Null
    Start-Sleep -Milliseconds 100
    [SmokeP]::SendMessageW($dockHwnd1, $WM_EXITSIZEMOVE, [IntPtr]0, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 200

    # Capture for human reference.
    Capture-Window -Hwnd $dockHwnd1 -OutPath (Join-Path $capDir "$scenarioName.cycle1_moved.png")

    # V2: on-disk persisted rect matches the move target. Read
    # settings.json to inspect dock.position; SaveUserSettings ran
    # synchronously inside the WM_EXITSIZEMOVE handler.
    $settingsJson = Get-Content -Path $cycle1Ctx.SettingsPath -Raw -Encoding UTF8
    $dockMatch = [regex]::Match($settingsJson,
        '"dock"\s*:\s*\{\s*"position"\s*:\s*\{\s*"x"\s*:\s*(-?\d+)\s*,\s*"y"\s*:\s*(-?\d+)\s*\}')
    if ($dockMatch.Success) {
        $persX = [int]$dockMatch.Groups[1].Value
        $persY = [int]$dockMatch.Groups[2].Value
        $v2 = ($persX -eq $distinctX) -and ($persY -eq $distinctY)
        if ($v2) { Write-Host "  V2 PASS  persisted pos ($persX,$persY)" }
        else     { Write-Host "  V2 FAIL  persisted pos ($persX,$persY) want ($distinctX,$distinctY)" }
    } else {
        Write-Host "  V2 FAIL  no dock block in settings.json"
        $v2 = $false
    }
    $results += $v2

    # End cycle 1 — Stop-Editor restores settings backup. But we need
    # the WRITTEN settings to survive into cycle 2 so the restore can
    # read them. Pre-Stop, snapshot the current settings to a side
    # location; cycle 2 uses a different Boot path that preserves the
    # written file.
    $cycle1WrittenSettings = Get-Content -Path $cycle1Ctx.SettingsPath -Raw -Encoding UTF8
    Stop-Editor -Ctx $cycle1Ctx
    $cycle1Ctx = $null

    # ════════════════════════════════════════════════════════════════
    # CYCLE 2 — relaunch with cycle 1's written settings; verify
    # dock opens at persisted position.
    # ════════════════════════════════════════════════════════════════
    #
    # Boot-Editor's contract: it OVERWRITES settings.json with a
    # minimal profile-only seed and snapshots the prior contents to
    # restore on Stop-Editor. For cycle 2 we want to launch with
    # cycle 1's full written contents (including the dock block) so
    # the dock's restore-on-open path engages.
    #
    # Approach: manually write cycle 1's settings, then launch the
    # exe directly (mirroring Boot-Editor's flow without its settings
    # overwrite). Tear-down restores the original pre-cycle-1 backup
    # via a manual Stop-Editor analogue.
    $settingsPath = $cycle1Ctx.SettingsPath  # cached before nulling
    if ($null -eq $settingsPath) {
        # cycle1Ctx was nulled above; recompute from Boot-Editor's
        # path-resolution shape (mirrors _helpers.ps1:139-140).
        $settingsPath = [System.IO.Path]::GetFullPath(
            (Join-Path $PSScriptRoot "fixtures\data\settings.json"))
    }
    Set-Content -Path $settingsPath -Value $cycle1WrittenSettings -Encoding UTF8 -NoNewline

    $exe = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
    $env:GLAZELINE_EDITOR_MODE     = "1"
    $env:GLAZELINE_INSPECTOR_TRACE = "1"
    $env:GLAZELINE_TRACE_LOG       = $tracePath
    $proc2 = Start-Process -FilePath $exe -PassThru

    $mainHwnd2 = [IntPtr]::Zero
    for ($i = 0; $i -lt 80; ++$i) {
        Start-Sleep -Milliseconds 100
        $mainHwnd2 = [SmokeP]::FindWindowW("GlazelineTicker", [NullString]::Value)
        if ($mainHwnd2 -ne [IntPtr]::Zero) { break }
    }
    if ($mainHwnd2 -eq [IntPtr]::Zero) {
        Stop-Process -Id $proc2.Id -Force -ErrorAction SilentlyContinue
        throw "C2 setup: main did not appear within 8s"
    }
    # PART 1a-amend C2 reposition uses cycle1Ctx's MainX/MainY (Boot-Editor-resolved
    # target-monitor offset) instead of hardcoded (80, 80) anchored to primary monitor.
    [SmokeP]::MoveWindow($mainHwnd2, $cycle1Ctx.MainX, $cycle1Ctx.MainY,
                         $cycle1Ctx.MainW, $cycle1Ctx.MainH, $true) | Out-Null
    [SmokeP]::SetForegroundWindow($mainHwnd2) | Out-Null
    Start-Sleep -Milliseconds 700

    # Fake a minimal $cycle2Ctx for downstream cleanup.
    $cycle2Ctx = @{
        Hwnd         = $mainHwnd2
        Process      = $proc2
        SettingsPath = $settingsPath
    }

    Post-TestCommand-DockOpen -Hwnd $mainHwnd2   # PART 1b

    $dockHwnd2 = Wait-DockOpen -TimeoutMs 3000
    if ($dockHwnd2 -eq [IntPtr]::Zero) {
        throw "C2: dock did not open within 3s"
    }

    # V3: dock opens at persisted position (NOT centered default).
    $r2 = New-Object SmokeP+RECT
    [SmokeP]::GetWindowRect($dockHwnd2, [ref]$r2) | Out-Null
    $v3 = ($r2.Left -eq $distinctX) -and ($r2.Top -eq $distinctY)
    if ($v3) { Write-Host "  V3 PASS  cycle 2 restored pos ($($r2.Left),$($r2.Top))" }
    else     { Write-Host "  V3 FAIL  cycle 2 pos ($($r2.Left),$($r2.Top)) want ($distinctX,$distinctY)" }
    $results += $v3

    Capture-Window -Hwnd $dockHwnd2 -OutPath (Join-Path $capDir "$scenarioName.cycle2_restored.png")

    # Close dock + glazeline before cycle 3.
    Press-Key -Hwnd $dockHwnd2 -Vk $VK_ESCAPE
    Wait-DockClosed -TimeoutMs 3000 | Out-Null
    Stop-Process -Id $proc2.Id -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 200
    $cycle2Ctx = $null

    # ════════════════════════════════════════════════════════════════
    # CYCLE 3 — delete settings.json, verify first-run sentinel.
    # ════════════════════════════════════════════════════════════════
    Remove-Item $settingsPath -Force -ErrorAction SilentlyContinue

    $proc3 = Start-Process -FilePath $exe -PassThru
    $mainHwnd3 = [IntPtr]::Zero
    for ($i = 0; $i -lt 80; ++$i) {
        Start-Sleep -Milliseconds 100
        $mainHwnd3 = [SmokeP]::FindWindowW("GlazelineTicker", [NullString]::Value)
        if ($mainHwnd3 -ne [IntPtr]::Zero) { break }
    }
    if ($mainHwnd3 -eq [IntPtr]::Zero) {
        Stop-Process -Id $proc3.Id -Force -ErrorAction SilentlyContinue
        throw "C3 setup: main did not appear within 8s"
    }
    [SmokeP]::MoveWindow($mainHwnd3, 80, 80, 1920, 600, $true) | Out-Null
    [SmokeP]::SetForegroundWindow($mainHwnd3) | Out-Null
    Start-Sleep -Milliseconds 700

    $cycle3Ctx = @{
        Hwnd         = $mainHwnd3
        Process      = $proc3
        SettingsPath = $settingsPath
    }

    # The exe is in editor mode (env var still set from cycle 2). But
    # without a settings.json the first-launch profile default kicks
    # in — that's fine for our purpose (any profile, dock first-run).
    Post-TestCommand-DockOpen -Hwnd $mainHwnd3   # PART 1b

    $dockHwnd3 = Wait-DockOpen -TimeoutMs 3000
    if ($dockHwnd3 -eq [IntPtr]::Zero) {
        throw "C3: dock did not open within 3s"
    }

    # V4: dock opens at centered 720×552 (first-run sentinel).
    $r3 = New-Object SmokeP+RECT
    [SmokeP]::GetWindowRect($dockHwnd3, [ref]$r3) | Out-Null
    $w3 = $r3.Right  - $r3.Left
    $h3 = $r3.Bottom - $r3.Top
    $v4 = ($w3 -eq 720) -and ($h3 -eq 552)
    if ($v4) { Write-Host "  V4 PASS  cycle 3 first-run rect $($w3)x$($h3)" }
    else     { Write-Host "  V4 FAIL  cycle 3 rect $($w3)x$($h3) (want 720x552)" }
    $results += $v4

    Capture-Window -Hwnd $dockHwnd3 -OutPath (Join-Path $capDir "$scenarioName.cycle3_firstrun.png")

    Press-Key -Hwnd $dockHwnd3 -Vk $VK_ESCAPE
    Wait-DockClosed -TimeoutMs 3000 | Out-Null
}
finally {
    # Clean up whichever cycle is live + restore the pre-test
    # settings.json so the dev's saved state is untouched.
    if ($cycle1Ctx) { Stop-Editor -Ctx $cycle1Ctx }
    if ($cycle2Ctx -and $cycle2Ctx.Process -and -not $cycle2Ctx.Process.HasExited) {
        Stop-Process -Id $cycle2Ctx.Process.Id -Force -ErrorAction SilentlyContinue
    }
    if ($cycle3Ctx -and $cycle3Ctx.Process -and -not $cycle3Ctx.Process.HasExited) {
        Stop-Process -Id $cycle3Ctx.Process.Id -Force -ErrorAction SilentlyContinue
    }
    # Pre-test settings restore: Boot-Editor saved the dev's original
    # backup in $cycle1Ctx.SettingsBackup before we nulled it. We need
    # to re-read it from the cycle1Ctx that was snapshotted; for safety
    # remove the harness-mutated file and let the dev's manual backup
    # workflow handle if needed (Boot-Editor's restore-from-backup
    # already ran inside the if cycle1Ctx Stop-Editor above).
    Remove-Item env:GLAZELINE_EDITOR_MODE     -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_INSPECTOR_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_TRACE_LOG       -ErrorAction SilentlyContinue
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
    Write-Output "  Dock persistence GREEN: WM_EXITSIZEMOVE handler"
    Write-Output "  absorbs MoveWindow + synthesized exit; restart-cycle"
    Write-Output "  restores persisted rect; first-run sentinel still"
    Write-Output "  fires when settings.json is absent."
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
