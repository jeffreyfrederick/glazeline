# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — container drag respects the draft model.
#
# Tests: a container drag mutates only g_cfg (in-memory draft); the canonical profile JSON
# on disk is unchanged until Ctrl+S. This is the same draft model leaf drags already use —
# container drags should NOT special-case persistence.
#
# Profile: "Nested Sidebar + Dashboard". Same drag gesture as the within-parent reorder
# gate (column tab → past grid midpoint), so the in-memory mutation definitely happens. The
# gate hashes the profile JSON pre- and post-drag and asserts equality (modulo the
# editor-driven settings.json save, which Boot-Editor backs up and restores separately).
#
# V-GATE PLAN:
#   V1: commit-reorder trace fires (proves the in-memory mutation happened — without this
#       V1, V2's "file unchanged" could just mean "the drag never ran").
#   V2: profile JSON file SHA-256 matches the pre-drag snapshot (proves Persist_SaveProfile
#       was NOT called — Stop-Editor force-kills the process, bypassing the WM_CLOSE save
#       prompt).
#
# Why force-kill: the editor's WM_CLOSE handler opens a Save/Discard/Cancel modal when
# Persist_DirtyCount > 0. Stop-Process bypasses WndProc entirely, so the file write never
# happens — matches the "user pulled the plug without saving" scenario the draft model is
# supposed to handle.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "container_drag_is_draft"
$tracePath     = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath   = Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json"
$profilePath   = [System.IO.Path]::GetFullPath($profilePath)

function FileSha($p) {
    $bytes = [System.IO.File]::ReadAllBytes($p)
    $sha   = [System.Security.Cryptography.SHA256]::Create()
    return ($sha.ComputeHash($bytes) | ForEach-Object { $_.ToString('x2') }) -join ''
}

$preHash = FileSha $profilePath

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"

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
        Write-Host "  SETUP FAIL  tab=$($null -ne $tab) grid=$($null -ne $grid)"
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
        Start-Sleep -Milliseconds 100   # input pacing: rest before release
        $lpUp = MakeLParam $ex $ey
        [SmokeP]::PostMessageW($ctx.Hwnd, $script:WM_LBUTTONUP, [IntPtr]0, $lpUp) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd

        # V1: in-memory mutation happened.
        $v1 = Expect-Trace $tracePath "drag: commit-reorder.*zone=''" "V1"
        $results += $v1
    }
}
finally {
    # Force-kill — bypasses WM_CLOSE Save/Discard modal so the
    # canonical JSON stays at its pre-drag state.
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

# V2: profile file unchanged.
$postHash = FileSha $profilePath
$v2 = ($preHash -eq $postHash)
if ($v2) {
    Write-Host "  V2 PASS  profile JSON unchanged (sha256=$($preHash.Substring(0,12))…)"
} else {
    Write-Host "  V2 FAIL  profile JSON CHANGED — drag mutated disk before save"
    Write-Host "           pre=$($preHash.Substring(0,16))…"
    Write-Host "           post=$($postHash.Substring(0,16))…"
}
$results += $v2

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
