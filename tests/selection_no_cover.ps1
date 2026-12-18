# ──────────────────────────────────────────────────────────────────────
# The selection sits exactly on what is drawn, and the editor draws nothing over a neighbor.
#
# Ticker With Alerts Fixture (alerts 240 Fixed | headlines Fill | clock) and "No Cover
# Overflow" (the Nested Overflow Fixture's shape: no_c is cut off by its 400 px row), at 100%,
# Overlay off, the mouse moved off the strip. Neither has content that moves (their roles
# have no items in the fixture content), so any change between grabs is the editor's.
# Runs on a temporary copy of tests/fixtures/data with "No Cover Overflow" added. For each selection the strip is captured with nothing selected and again with
# the item selected; inside every neighbor the two captures must match, except the frame's
# one-pixel line and the soft glow, a halo that reaches 26 px past the frame on every side
# (selection_glow_handles checks it). Handles show only near the pointer, which is off the
# strip here, so none is drawn.
#   V1 — Alerts: the frame (selection-frame), the tag's box (selection-box) and the tag
#        and quick bar's left edge match the drawn rect (zone-drawn).
#   V2 — Alerts: nothing changed in Headlines or the clock beyond the glow.
#   V3 — Headlines: frame and tag box match its drawn rect.
#   V4 — Headlines: nothing changed in Alerts or the clock beyond the glow.
#   V5 — no_c (cut off): frame and tag box sit on its visible part.
#   V6 — no_c: nothing changed in no_d beyond the glow.
#
# Reads the zone-drawn, selection-frame, selection-box, quickbar-rect and chrome-rect test
# traces and the captured pixels, and waits on the "glow done" and "input animation done"
# lines before each grab; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "selection_no_cover"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$DIFF_LEVEL  = 12   # a channel differing by more than this counts as drawn over
$HANDLE_HALF = 7    # half the square kept clear around a handle (8 px handle, its outline, AA)
$BAR_PAD     = 4    # the quick bar pads its pills by s4
$GLOW_WAIT_MS = 3000   # the selection fade (0.18 s) has written its "glow done" line
$QUIET_WAIT_MS = 6000  # the editor went quiet: 2 s after the last message, plus a tick
$SELECT_DONE = '^\[editor\] glow done which=select t=1$'
$SHOW_CHANGED = 6   # changed pixels listed in the log
$GLOW_REACH  = 26   # EditorDepth::selectGlow.blur: how far the glow reaches past the frame

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-Drawn([string]$zone) {
    $t = Select-String -Path $tracePath -Pattern ('zone-drawn idx=\d+ zone="' + $zone + '" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) vis_x=(-?\d+) vis_w=(\d+)') |
         Select-Object -Last 1
    if (-not $t) { throw "no zone-drawn for $zone" }
    $g = $t.Matches[0].Groups
    return @{ X = [int]$g[5].Value; Y = [int]$g[2].Value; W = [int]$g[6].Value; H = [int]$g[4].Value }
}
function Get-Last([string]$pattern) {
    $t = Select-String -Path $tracePath -Pattern $pattern | Select-Object -Last 1
    if (-not $t) { return $null }
    return $t.Matches[0].Groups
}
function Get-Frame {
    $g = Get-Last 'selection-frame x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    if (-not $g) { return $null }
    return @{ X = [int]$g[1].Value; Y = [int]$g[2].Value; W = [int]$g[3].Value; H = [int]$g[4].Value }
}
function Get-Box {
    $g = Get-Last 'selection-box x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) tag_x=(-?\d+) tag_y=(-?\d+)'
    if (-not $g) { return $null }
    return @{ X = [int]$g[1].Value; Y = [int]$g[2].Value; W = [int]$g[3].Value; H = [int]$g[4].Value; TagX = [int]$g[5].Value }
}
function Get-FirstPillX {
    $lines = @(Select-String -Path $tracePath -Pattern '\[editor\] quickbar-rect label="[^"]*" x=(-?\d+)')
    if ($lines.Count -eq 0) { return $null }
    # The newest block's first pill: the last line whose predecessor is not a quickbar line.
    $all = @(Get-Content $tracePath)
    for ($i = $all.Count - 1; $i -ge 0; --$i) {
        if ($all[$i] -match '\[editor\] quickbar-rect label="[^"]*" x=(-?\d+)') {
            if ($i -eq 0 -or $all[$i - 1] -notmatch 'quickbar-rect') { return [int]$Matches[1] }
        }
    }
    return $null
}
function Get-ChromeRect([string]$which) {
    $g = Get-Last "chrome-rect which=$which stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
    if (-not $g) { return $null }
    return @{ X = [int]$g[1].Value; Y = [int]$g[2].Value; W = [int]$g[3].Value; H = [int]$g[4].Value }
}
function Same-Rect($a, $b) {
    return ($null -ne $a) -and ($null -ne $b) -and [Math]::Abs($a.X - $b.X) -le 1 -and [Math]::Abs($a.W - $b.W) -le 1 -and
           [Math]::Abs($a.Y - $b.Y) -le 1 -and [Math]::Abs($a.H - $b.H) -le 1
}
function Move-Off {
    $root = Get-Last 'zone-rect idx=0 zone="" parent=-1 .* x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $x = [int]$root[1].Value + 8; $y = [int]$root[2].Value + [int]$root[4].Value + 300
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]0, (MakeLParam $x $y)) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}
# The strip as BGRA bytes: @{ X; Y; W; H; Stride; Bytes }. With -Since (a trace mark taken
# before Select-At) waits for the selection fade's "glow done" line; without it, for the
# editor to go quiet (every fade any input started is over).
function Grab-Strip([long]$Since = -1) {
    Move-Off
    if ($Since -ge 0) {
        $null = Wait-Trace -TracePath $tracePath -Pattern $SELECT_DONE -Since $Since -TimeoutMs $GLOW_WAIT_MS
    } else {
        $m = Get-TraceMark $tracePath   # after Move-Off's sync: every input so far is handled
        $null = Wait-Trace -TracePath $tracePath -Pattern '^\[editor\] input animation done$' -Since $m -TimeoutMs $QUIET_WAIT_MS
    }
    $root = Get-Last 'zone-rect idx=0 zone="" parent=-1 .* x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $r = @{ X = [int]$root[1].Value; Y = [int]$root[2].Value; W = [int]$root[3].Value; H = [int]$root[4].Value }
    $pt = New-Object SmokeP+POINT
    $pt.X = $r.X; $pt.Y = $r.Y
    [SmokeP]::ClientToScreen($ctx.Hwnd, [ref]$pt) | Out-Null
    $bmp = New-Object System.Drawing.Bitmap $r.W, $r.H, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $gr = [System.Drawing.Graphics]::FromImage($bmp)
    try {
        $gr.CopyFromScreen($pt.X, $pt.Y, 0, 0, [System.Drawing.Size]::new($r.W, $r.H))
        $data = $bmp.LockBits([System.Drawing.Rectangle]::new(0, 0, $r.W, $r.H),
                              [System.Drawing.Imaging.ImageLockMode]::ReadOnly, $bmp.PixelFormat)
        $bytes = New-Object byte[] ($data.Stride * $r.H)
        [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0, $bytes, 0, $bytes.Length)
        $r.Stride = $data.Stride
        $bmp.UnlockBits($data)
    } finally { $gr.Dispose(); $bmp.Dispose() }
    $r.Bytes = $bytes
    # The clock's text as drawn when grabbed (clock-text trace, written when it changes).
    $ct = Select-String -Path $tracePath -Pattern 'clock-text text="([^"]*)"' | Select-Object -Last 1
    $r.Clock = if ($ct) { $ct.Matches[0].Groups[1].Value } else { "" }
    return $r
}
# Pixels inside $area (client rect) that differ between two grabs, skipping the columns in
# $skipCols and the squares around $handles (client points).
function Count-Changed($a, $b, $area, [int[]]$skipCols, $handles) {
    $n = 0
    $x0 = [Math]::Max($area.X, $a.X); $x1 = [Math]::Min($area.X + $area.W, $a.X + $a.W)
    $y0 = [Math]::Max($area.Y, $a.Y); $y1 = [Math]::Min($area.Y + $area.H, $a.Y + $a.H)
    for ($y = $y0; $y -lt $y1; ++$y) {
        for ($x = $x0; $x -lt $x1; ++$x) {
            if ($skipCols -contains $x) { continue }
            $nearHandle = $false
            foreach ($h in $handles) {
                if ([Math]::Abs($x - $h.X) -le $HANDLE_HALF -and [Math]::Abs($y - $h.Y) -le $HANDLE_HALF) { $nearHandle = $true; break }
            }
            if ($nearHandle) { continue }
            $o = ($y - $a.Y) * $a.Stride + ($x - $a.X) * 4
            for ($c = 0; $c -lt 3; ++$c) {
                if ([Math]::Abs([int]$a.Bytes[$o + $c] - [int]$b.Bytes[$o + $c]) -gt $DIFF_LEVEL) {
                    if ($n -lt $SHOW_CHANGED) {   # where, for the log
                        Write-Host ("    changed at {0},{1}: {2},{3},{4} -> {5},{6},{7}" -f $x, $y,
                            $a.Bytes[$o + 2], $a.Bytes[$o + 1], $a.Bytes[$o], $b.Bytes[$o + 2], $b.Bytes[$o + 1], $b.Bytes[$o])
                    }
                    ++$n; break
                }
            }
        }
    }
    return $n
}
# The part of a neighbor's area farther than the glow's reach from the frame's sides.
function Beyond-Glow($area, $f) {
    $x0 = $area.X; $x1 = $area.X + $area.W
    $gl = $f.X - 1 - $GLOW_REACH; $gr = $f.X + $f.W + $GLOW_REACH
    if ($x0 -ge $f.X) { $x0 = [Math]::Max($x0, $gr) } else { $x1 = [Math]::Min($x1, $gl) }
    return @{ X = $x0; Y = $area.Y; W = [Math]::Max(0, $x1 - $x0); H = $area.H }
}
# The eight handle points of a frame box (corners and edge middles), client pixels.
function Handle-Points($f) {
    $xs = @($f.X, ($f.X + [int]($f.W / 2)), ($f.X + $f.W))
    $ys = @($f.Y, ($f.Y + [int]($f.H / 2)), ($f.Y + $f.H))
    $pts = @()
    foreach ($x in $xs) { foreach ($y in $ys) { $pts += @{ X = $x; Y = $y } } }
    return $pts
}
function Select-At([int]$x, [int]$y) {
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Click-At -Hwnd $ctx.Hwnd -X $x -Y $y
    Sync-Editor -Hwnd $ctx.Hwnd
}
# Checks that the frame and tag box sit on $drawn; returns @{ Ok; Text; Frame }.
function Check-Placement($drawn, [bool]$withBar) {
    $f = Get-Frame; $b = Get-Box
    $ok = (Same-Rect $f $drawn) -and (Same-Rect $b $drawn) -and ($b.TagX -eq $b.X)
    $px = $null
    if ($withBar) { $px = Get-FirstPillX; $ok = $ok -and ($null -ne $px) -and ($px - $BAR_PAD -eq $b.X) }
    $text = ("drawn {0},{1} {2}x{3}; frame {4},{5} {6}x{7}; box {8},{9} {10}x{11}; tag x {12}; bar x {13}" -f `
        $drawn.X, $drawn.Y, $drawn.W, $drawn.H, $f.X, $f.Y, $f.W, $f.H, $b.X, $b.Y, $b.W, $b.H, $b.TagX, $px)
    return @{ Ok = $ok; Text = $text; Frame = $f }
}

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
Set-Content (Join-Path $tmp "profiles\no-cover-overflow.json") @'
{
  "name": "No Cover Overflow",
  "container_width": 1280,
  "container_height": 48,
  "zones": [
    { "role": "alerts", "id": "no_a", "layout_mode": "static" },
    { "role": "alerts", "id": "no_b", "layout_mode": "static" },
    { "role": "alerts", "id": "no_c", "layout_mode": "static" },
    { "role": "headlines", "id": "no_d", "layout_mode": "static" }
  ],
  "profile_layout": { "type": "row", "children": [
    { "zone": "no_a", "row_width": 300 },
    { "layout": { "type": "row", "children": [ { "zone": "no_b", "row_width": 300 }, { "zone": "no_c", "row_width": 300 } ] }, "row_width": 400 },
    { "zone": "no_d", "flex": 1 } ] }
}
'@ -NoNewline
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp
function Boot([string]$profileName) {
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
    return Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 900 -NoOverlay
}

try {
$ctx = Boot "Ticker With Alerts Fixture"
try {
    $al = Get-Drawn "alerts"; $hl = Get-Drawn "headlines"; $cl = Get-ChromeRect "clock"
    if ($null -eq $cl -or $cl.W -le 0) { throw "INFRA -- no clock on the strip" }
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    $base = Grab-Strip

    # V1, V2
    $m = Get-TraceMark $tracePath
    Select-At ($al.X + [int]($al.W / 2)) ($al.Y + [int]($al.H / 2))
    $sel = Grab-Strip -Since $m
    if ($sel.Clock -ne $base.Clock) {   # the clock's minute turned between the grabs: grab again
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
        $base = Grab-Strip
        $m = Get-TraceMark $tracePath
        Select-At ($al.X + [int]($al.W / 2)) ($al.Y + [int]($al.H / 2))
        $sel = Grab-Strip -Since $m
    }
    $p = Check-Placement $al $true
    $results += Report $p.Ok ("V1: Alerts: " + $p.Text)
    $hp = Handle-Points $p.Frame
    $line = @(($p.Frame.X - 1), ($p.Frame.X + $p.Frame.W))   # the frame's line: one pixel outside the box
    $nH = Count-Changed $base $sel (Beyond-Glow $hl $p.Frame) $line @()
    $nC = Count-Changed $base $sel (Beyond-Glow $cl $p.Frame) $line @()
    $results += Report (($nH -eq 0) -and ($nC -eq 0)) ("V2: Alerts selected: changed pixels in Headlines {0}, clock {1}" -f $nH, $nC)

    # V3, V4
    $m = Get-TraceMark $tracePath
    Select-At ($hl.X + [int]($hl.W / 2)) ($hl.Y + [int]($hl.H / 2))
    $sel = Grab-Strip -Since $m
    $p = Check-Placement $hl $true
    $results += Report $p.Ok ("V3: Headlines: " + $p.Text)
    $hp = Handle-Points $p.Frame
    $line = @(($p.Frame.X - 1), ($p.Frame.X + $p.Frame.W))
    if ($sel.Clock -ne $base.Clock) {   # the clock's minute turned between the grabs: grab again
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
        $base = Grab-Strip
        $m = Get-TraceMark $tracePath
        Select-At ($hl.X + [int]($hl.W / 2)) ($hl.Y + [int]($hl.H / 2))
        $sel = Grab-Strip -Since $m
    }
    $nA = Count-Changed $base $sel (Beyond-Glow $al $p.Frame) $line @()
    $nC = Count-Changed $base $sel (Beyond-Glow $cl $p.Frame) $line @()
    $results += Report (($nA -eq 0) -and ($nC -eq 0)) ("V4: Headlines selected: changed pixels in Alerts {0}, clock {1}" -f $nA, $nC)
}
finally { Stop-Editor -Ctx $ctx }

$ctx = Boot "No Cover Overflow"
try {
    $nc = Get-Drawn "no_c"; $nd = Get-Drawn "no_d"
    $cut = $nc.W -gt 0 -and $nc.W -lt 300
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    $base = Grab-Strip

    # V5, V6
    $m = Get-TraceMark $tracePath
    Select-At ($nc.X + [int]($nc.W / 2)) ($nc.Y + [int]($nc.H / 2))
    $sel = Grab-Strip -Since $m
    $p = Check-Placement $nc $false
    $results += Report ($cut -and $p.Ok) ("V5: no_c cut off {0}: {1}" -f $cut, $p.Text)
    $hp = Handle-Points $p.Frame
    $line = @(($p.Frame.X - 1), ($p.Frame.X + $p.Frame.W))
    $nD = Count-Changed $base $sel (Beyond-Glow $nd $p.Frame) $line @()
    $results += Report ($nD -eq 0) ("V6: no_c selected: changed pixels in no_d {0}" -f $nD)
}
finally { Stop-Editor -Ctx $ctx }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
