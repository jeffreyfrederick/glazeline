# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — container drag undo roundtrip.
#
# Tests: a container drag captures an undo snapshot via Editor_Undo_Begin (at
# threshold-cross), commits via Editor_Undo_Commit (at LBUP), and is fully reversible via
# Ctrl+Z (Editor_Undo). The memento-style undo (Persist_CloneProfile of the full
# DisplayProfile) means container drag inherits undo automatically — no per-op inverse
# machinery needed. This gate proves the automatic inheritance actually works end-to-end.
#
# Profile: "Nested Sidebar + Dashboard". Same drag gesture as the reorder + draft gates.
#
# V-GATE PLAN:
#   V1: commit-reorder fires (drag mutation lands in g_cfg).
#   V2: post-undo+save STRUCTURAL DUMP matches the pre-drag dump. Uses the offline
#       GLAZELINE_LAYOUT_DUMP_DIR mechanism (same one boot_default uses) — a
#       layout-resolved snapshot that's independent of JSON serialization formatting.
#
# Why structural dump and not file-hash: the canonical save serializer normalizes JSON
# formatting (key order, whitespace, %g number emission). Even a save-with-no-edits changes
# the file hash relative to the hand-authored original. Hash comparison would conflate
# "undo restored exactly" with "save format byte-stable" — only the first is in scope for
# this gate. The dump is the right signal: it represents the layout-resolved structural
# state, which is what undo is supposed to round-trip.
#
# Command codes:
#   cmd 9  → Persist_SaveProfile (Ctrl+S menu path)
#   cmd 12 → Editor_Undo (Ctrl+Z menu path)
# Both route through Editor_DispatchMenuCmd. PostMessage WM_COMMAND is the harness's only
# viable route (synthetic key input doesn't update GetKeyState(VK_CONTROL) for the
# Ctrl+Z/Ctrl+S keybinds).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "container_drag_undo_roundtrip"
$tracePath     = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath   = Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json"
$profilePath   = [System.IO.Path]::GetFullPath($profilePath)
$exePath       = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path

# Backup so a failed run that wrote to the file leaves the dev's
# slate untouched.
$preBackup = Get-Content -Path $profilePath -Raw -Encoding UTF8

function Take-StructuralDump {
    param([string]$Label)
    $tempDir = Join-Path $PSScriptRoot "_runs\${scenarioName}_dump_$Label"
    if (Test-Path $tempDir) { Remove-Item -Recurse -Force $tempDir }
    New-Item -ItemType Directory -Path $tempDir -Force | Out-Null
    $env:GLAZELINE_LAYOUT_DUMP_DIR = $tempDir
    try {
        & $exePath | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "dump exit code $LASTEXITCODE" }
    } finally {
        Remove-Item env:GLAZELINE_LAYOUT_DUMP_DIR -ErrorAction SilentlyContinue
    }
    $dumpFile = Join-Path $tempDir "Nested_Sidebar__Dashboard.txt"
    if (-not (Test-Path $dumpFile)) {
        throw "expected dump file missing: $dumpFile"
    }
    return [System.IO.File]::ReadAllBytes($dumpFile)
}

function BytesEqual($a, $b) {
    if ($a.Length -ne $b.Length) { return $false }
    for ($i = 0; $i -lt $a.Length; ++$i) {
        if ($a[$i] -ne $b[$i]) { return $false }
    }
    return $true
}

$preDump = Take-StructuralDump -Label "pre"

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"

$WM_COMMAND = 0x0111
$CMD_SAVE   = 9
$CMD_UNDO   = 12

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath

$results = @()

try {
    $tabPat       = 'tab-rect idx=1 depth=\d+ isContainer=1 parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $containerPat = 'container-rect idx=5 depth=\d+ parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $tab = $null; $grid = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat)       { $tab  = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] } }
        elseif ($line -match $containerPat) { $grid = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] } }
    }
    if ($null -eq $tab -or $null -eq $grid) {
        Write-Host "  SETUP FAIL"
        $results += $false
    } else {
        $sx = $tab.X + [int]($tab.W / 2)
        $sy = $tab.Y + [int]($tab.H / 2)
        $ex = $grid.X + $grid.W - 4   # just inside the grid's right side: beside it, in the root
        $ey = $grid.Y + [int]($grid.H / 2)

        $lp = MakeLParam $sx $sy
        [SmokeP]::PostMessageW($ctx.Hwnd, $script:WM_LBUTTONDOWN, [IntPtr]$script:MK_LBUTTON, $lp) | Out-Null
        Start-Sleep -Milliseconds 80   # input pacing: press, then move
        $steps = 10
        for ($i = 1; $i -le $steps; ++$i) {
            $nx = $sx + [int][math]::Round(($ex - $sx) * $i / $steps)
            $ny = $sy + [int][math]::Round(($ey - $sy) * $i / $steps)
            $lpM = MakeLParam $nx $ny
            [SmokeP]::PostMessageW($ctx.Hwnd, $script:WM_MOUSEMOVE, [IntPtr]$script:MK_LBUTTON, $lpM) | Out-Null
            Start-Sleep -Milliseconds 30   # input pacing: the pointer's speed
        }
        Start-Sleep -Milliseconds 100   # input pacing: hold before the release
        $lpUp = MakeLParam $ex $ey
        [SmokeP]::PostMessageW($ctx.Hwnd, $script:WM_LBUTTONUP, [IntPtr]0, $lpUp) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd

        $v1 = Expect-Trace $tracePath "drag: commit-reorder.*zone=''" "V1"
        $results += $v1

        # Ctrl+Z: revert g_cfg in-memory to pre-drag state.
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd

        # Ctrl+S: write the reverted state to disk. Save serializer
        # normalizes JSON formatting; the resulting file's STRUCTURE
        # must still match pre-drag (verified via dump below).
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

# V2: post-undo+save structural dump matches pre-drag dump.
$postDump = Take-StructuralDump -Label "post"
$v2 = BytesEqual $preDump $postDump
if ($v2) {
    Write-Host "  V2 PASS  post-undo+save structural dump matches pre-drag"
} else {
    Write-Host "  V2 FAIL  structural dump DIFFERS — undo did not restore exactly"
    # Restore so dev's profile isn't left in the post-save canonical
    # format (functionally equivalent but visually different).
    Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline
    Write-Host "         (restored profile file from pre-run backup)"
}
$results += $v2

# Restore the profile JSON to its pre-test contents regardless of
# pass/fail. The save serializer normalizes the format even on a
# successful round-trip, which would leave the dev's hand-authored
# file replaced with the canonical form. Pre-run backup is the
# authoritative version.
Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline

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
