# ──────────────────────────────────────────────────────────────────────
# drag_rebuild_refs.ps1 -- a zone drag that is still in flight when the layout is rebuilt
# under it.
#
# PROFILE: Nested Sidebar + Dashboard. side_weather sits in the nested column, so the drag
# holds a pointer to that column. The layout file is restored at the end (Save rewrites it).
#
#   V1 = a drag of side_weather starts
#   V2 = Save mid-drag cancels the drag first (Save replaces the profile and the column with
#        it); moving on and releasing neither commits a move nor crashes
#   V3 = Delete mid-drag removes side_weather while the drag's snap-back is still running,
#        and Undo brings it back (the delete's undo step was once dropped by a cancel that
#        re-ran the layout from inside the layout's own tween pass)
#
# Runs with GLAZELINE_POISON_STALE=1 (see render_layout.cpp).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "drag_rebuild_refs"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json"))
$WM_COMMAND   = 0x0111
$CMD_SAVE     = 9
$CMD_UNDO     = 12
$CMD_DELETE   = 32
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Trace-LineCount { return @(Get-Content $tracePath).Count }
# Lines matching $pattern written after line $from.
function Lines-After([string]$pattern, [int]$from) {
    $lines = @(Get-Content $tracePath)
    $out = @()
    for ($i = $from; $i -lt $lines.Count; $i++) { if ($lines[$i] -match $pattern) { $out += $lines[$i] } }
    return ,$out
}
# Centre of side_weather from the newest zone-rect line, or $null.
function Weather-Point {
    $m = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match 'zone-rect idx=\d+ zone="side_weather" .* x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') { $m = $Matches.Clone() }
    }
    if ($null -eq $m) { return $null }
    return @{ X = [int]$m[1] + [int]([int]$m[3] / 2); Y = [int]$m[2] + [int]([int]$m[4] / 2) }
}
function Post([int]$msg, [int]$wp, [int]$x, [int]$y) {
    [SmokeP]::PostMessageW($ctx.Hwnd, $msg, [IntPtr]$wp, (MakeLParam $x $y)) | Out-Null
}
function Command([int]$cmd) {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
}
# Press on side_weather and move a little down, past the drag threshold, inside its column.
function Start-Drag($pt) {
    Post $script:WM_LBUTTONDOWN $script:MK_LBUTTON $pt.X $pt.Y
    Start-Sleep -Milliseconds 80   # input pacing: press, then move
    for ($i = 1; $i -le 4; ++$i) {
        Post $script:WM_MOUSEMOVE $script:MK_LBUTTON $pt.X ($pt.Y + 3 * $i)
        Start-Sleep -Milliseconds 30   # input pacing: the pointer's speed
    }
    Sync-Editor -Hwnd $ctx.Hwnd
}

$profileBackup = [System.IO.File]::ReadAllBytes($profilePath)
$env:GLAZELINE_HOVER_TRACE  = "1"
$env:GLAZELINE_DRAG_TRACE   = "1"
$env:GLAZELINE_POISON_STALE = "1"
$ctx = $null
try {
    $ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
    $pt = Weather-Point
    if ($null -eq $pt) { throw "INFRA -- no zone-rect for side_weather" }

    # V1: the drag starts
    $from = Trace-LineCount
    Start-Drag $pt
    $entered = (Lines-After 'drag: mode-entered ' $from).Count -eq 1
    $results += Report $entered "V1: drag of side_weather started"

    # V2: Save mid-drag, then keep moving and release
    $from = Trace-LineCount
    Command $CMD_SAVE
    Sync-Editor -Hwnd $ctx.Hwnd
    for ($i = 1; $i -le 4; ++$i) {
        Post $script:WM_MOUSEMOVE $script:MK_LBUTTON $pt.X ($pt.Y + 12 + 4 * $i)
        Start-Sleep -Milliseconds 30   # input pacing: the pointer's speed
    }
    Post $script:WM_LBUTTONUP 0 $pt.X ($pt.Y + 28)
    Sync-Editor -Hwnd $ctx.Hwnd
    $cancelled = (Lines-After 'drag: cancel reason=profile-replaced ' $from).Count -eq 1
    $committed = (Lines-After 'drag: commit-' $from).Count
    $alive     = -not $ctx.Process.HasExited
    $results += Report ($cancelled -and $committed -eq 0 -and $alive) `
                       ("V2: Save cancelled the drag first (cancelled={0} commits={1} running={2})" -f $cancelled, $committed, $alive)

    # V3: Delete mid-drag, then Undo
    $pt = Weather-Point
    if ($null -eq $pt) { throw "INFRA -- no zone-rect for side_weather after V2" }
    $from = Trace-LineCount
    Start-Drag $pt
    Command $CMD_DELETE
    Sync-Editor -Hwnd $ctx.Hwnd
    $deleted = (Lines-After "delete kind=leaf id='side_weather'" $from).Count -eq 1
    Post $script:WM_LBUTTONUP 0 $pt.X ($pt.Y + 12)
    Sync-Editor -Hwnd $ctx.Hwnd
    $fromUndo = Trace-LineCount
    Command $CMD_UNDO
    Sync-Editor -Hwnd $ctx.Hwnd
    $back  = (Lines-After 'zone-rect idx=\d+ zone="side_weather" ' $fromUndo).Count -ge 1
    $alive = -not $ctx.Process.HasExited
    $results += Report ($deleted -and $back -and $alive) `
                       ("V3: Delete mid-drag, then Undo brings side_weather back (deleted={0} back={1} running={2})" -f $deleted, $back, $alive)
}
finally {
    if ($null -ne $ctx) { Stop-Editor -Ctx $ctx }
    Remove-Item env:GLAZELINE_HOVER_TRACE  -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE   -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_POISON_STALE -ErrorAction SilentlyContinue
    [System.IO.File]::WriteAllBytes($profilePath, $profileBackup)
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
