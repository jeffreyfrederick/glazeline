# ──────────────────────────────────────────────────────────────────────
# The selection glow shows on all four sides, and a resize handle shows only near the pointer.
#
# Ticker With Alerts Fixture (alerts 240 Fixed | headlines Fill | clock) at 100%, Overlay off.
# Each grab covers the strip plus a margin above and below it. Nothing on this layout moves.
#   V1 — Headlines selected: the glow brightens the area just outside every side, including
#        over Alerts on the left and the clock on the right.
#   V2 — Alerts selected: the glow shows on its right side, over Headlines.
#   V3 — Alerts selected, pointer off the strip: no handle; nothing inside Alerts changed.
#   V4 — Pointer near Alerts' right edge, away from its middle: the edge's handle is drawn.
#   V5 — Dragging that edge from the same point (not its middle) resizes Alerts; Undo
#        brings back 240.
#
# Reads the zone-drawn, selection-frame and zone-rect test traces and the captured pixels, and
# waits on the "glow done" and "input animation done" lines before each grab;
# never saves (runs on a temporary copy of tests/fixtures/data).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "selection_glow_handles"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$MARGIN      = 32   # rows grabbed above and below the strip (past the glow's 26 px reach)
$SIDE_BAND   = 8    # width of the band just outside a side where the glow is measured
$SIDE_GAP    = 2    # skip the frame's line and the pixel beside it
$GLOW_GAIN   = 3.0  # least average brightening (0..255) that counts as glow
$DIFF_LEVEL  = 12   # a channel differing by more than this counts as drawn
$NEAR_TOP    = 6    # pointer this far below the top edge: near the edge, far from its middle
$DRAG_BY     = 24   # px the right edge is dragged (a token)
$GLOW_WAIT_MS = 3000   # a glow fade (0.18 s at most) has written its "glow done" line
$QUIET_WAIT_MS = 6000  # the editor went quiet: 2 s after the last message, plus a tick
$SELECT_DONE = '^\[editor\] glow done which=select t=1$'
$HOVER_DONE  = '^\[editor\] glow done which=hover t=1$'
$CMD_UNDO    = 12   # the editor's Undo command id
$WM_COMMAND  = 0x0111

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-Last([string]$pattern) {
    $t = Select-String -Path $tracePath -Pattern $pattern | Select-Object -Last 1
    if (-not $t) { return $null }
    return $t.Matches[0].Groups
}
function Get-Drawn([string]$zone) {
    $g = Get-Last ('zone-drawn idx=\d+ zone="' + $zone + '" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) vis_x=(-?\d+) vis_w=(\d+)')
    if (-not $g) { throw "no zone-drawn for $zone" }
    return @{ X = [int]$g[5].Value; Y = [int]$g[2].Value; W = [int]$g[6].Value; H = [int]$g[4].Value }
}
function Get-Frame {
    $g = Get-Last 'selection-frame x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    if (-not $g) { return $null }
    return @{ X = [int]$g[1].Value; Y = [int]$g[2].Value; W = [int]$g[3].Value; H = [int]$g[4].Value }
}
function Get-Root {
    $g = Get-Last 'zone-rect idx=0 zone="" parent=-1 .* x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    return @{ X = [int]$g[1].Value; Y = [int]$g[2].Value; W = [int]$g[3].Value; H = [int]$g[4].Value }
}
function Move-To([int]$x, [int]$y) {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]0, (MakeLParam $x $y)) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Move-Off { $r = Get-Root; Move-To ($r.X + 8) ($r.Y + $r.H + 300) }
# A hover needs the real pointer over the window: a posted move alone is followed at once by
# WM_MOUSELEAVE, which clears it. Moves the real pointer to a client point (put back at the end).
Add-Type -Namespace GlowTest -Name Cursor -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
[System.Runtime.InteropServices.DllImport("user32.dll")] public static extern bool GetCursorPos(out long p);
'@
function Hover-At([int]$x, [int]$y) {
    $pt = New-Object SmokeP+POINT
    $pt.X = $x; $pt.Y = $y
    [SmokeP]::ClientToScreen($ctx.Hwnd, [ref]$pt) | Out-Null
    [GlowTest.Cursor]::SetCursorPos($pt.X, $pt.Y) | Out-Null
    Move-To $x $y
}
# The strip plus $MARGIN rows above and below, as BGRA bytes: @{ X; Y; W; H; Stride; Bytes }.
# Waits first for the line matching $WaitFor written after trace mark $Since (a mark taken
# before the input that started the fade), or with no $WaitFor for the editor to go quiet
# (every fade any input started is over).
function Grab([switch]$KeepPointer, [string]$WaitFor = "", [long]$Since = 0) {
    if (-not $KeepPointer) { Move-Off }
    if ($WaitFor) {
        $null = Wait-Trace -TracePath $tracePath -Pattern $WaitFor -Since $Since -TimeoutMs $GLOW_WAIT_MS
    } else {
        $m = Get-TraceMark $tracePath   # after Move-Off's sync: every input so far is handled
        $null = Wait-Trace -TracePath $tracePath -Pattern '^\[editor\] input animation done$' -Since $m -TimeoutMs $QUIET_WAIT_MS
    }
    $root = Get-Root
    $r = @{ X = $root.X; Y = $root.Y - $MARGIN; W = $root.W; H = $root.H + 2 * $MARGIN }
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
    return $r
}
# Average brightening (sel minus base, mean of the three channels) over a client rect.
function Gain($a, $b, $x0, $y0, $x1, $y1) {
    $x0 = [Math]::Max($x0, $a.X); $x1 = [Math]::Min($x1, $a.X + $a.W)
    $y0 = [Math]::Max($y0, $a.Y); $y1 = [Math]::Min($y1, $a.Y + $a.H)
    $sum = 0.0; $n = 0
    for ($y = $y0; $y -lt $y1; ++$y) {
        for ($x = $x0; $x -lt $x1; ++$x) {
            $o = ($y - $a.Y) * $a.Stride + ($x - $a.X) * 4
            for ($c = 0; $c -lt 3; ++$c) { $sum += [int]$b.Bytes[$o + $c] - [int]$a.Bytes[$o + $c] }
            ++$n
        }
    }
    if ($n -eq 0) { return 0.0 }
    return $sum / (3 * $n)
}
# Pixels that differ by more than $DIFF_LEVEL in a channel, over a client rect.
function Changed($a, $b, $x0, $y0, $x1, $y1) {
    $n = 0
    for ($y = $y0; $y -lt $y1; ++$y) {
        for ($x = $x0; $x -lt $x1; ++$x) {
            $o = ($y - $a.Y) * $a.Stride + ($x - $a.X) * 4
            for ($c = 0; $c -lt 3; ++$c) {
                if ([Math]::Abs([int]$a.Bytes[$o + $c] - [int]$b.Bytes[$o + $c]) -gt $DIFF_LEVEL) { ++$n; break }
            }
        }
    }
    return $n
}
# Glow gain just outside each side of frame $f: @{ L; R; T; B }.
function Side-Gains($base, $sel, $f) {
    $l = $f.X - $SIDE_GAP; $r = $f.X + $f.W + $SIDE_GAP
    $t = $f.Y - $SIDE_GAP; $b = $f.Y + $f.H + $SIDE_GAP
    return @{
        L = Gain $base $sel ($l - $SIDE_BAND) $f.Y $l ($f.Y + $f.H)
        R = Gain $base $sel $r $f.Y ($r + $SIDE_BAND) ($f.Y + $f.H)
        T = Gain $base $sel $f.X ($t - $SIDE_BAND) ($f.X + $f.W) $t
        B = Gain $base $sel $f.X $b ($f.X + $f.W) ($b + $SIDE_BAND)
    }
}
function Select-At([int]$x, [int]$y) {
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd
    Click-At -Hwnd $ctx.Hwnd -X $x -Y $y
    Sync-Editor -Hwnd $ctx.Hwnd
}

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp
$profileName = "Ticker With Alerts Fixture"
Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline

try {
$ctx = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 900 -NoOverlay
try {
    $al = Get-Drawn "alerts"; $hl = Get-Drawn "headlines"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    $base = Grab

    # V1
    $m = Get-TraceMark $tracePath
    Select-At ($hl.X + [int]($hl.W / 2)) ($hl.Y + [int]($hl.H / 2))
    $sel = Grab -WaitFor $SELECT_DONE -Since $m
    $f = Get-Frame
    $g = Side-Gains $base $sel $f
    $ok = ($g.L -ge $GLOW_GAIN) -and ($g.R -ge $GLOW_GAIN) -and ($g.T -ge $GLOW_GAIN) -and ($g.B -ge $GLOW_GAIN)
    $results += Report $ok ("V1: Headlines glow gain left {0:N1} (over Alerts), right {1:N1} (over the clock), top {2:N1}, bottom {3:N1}" -f $g.L, $g.R, $g.T, $g.B)

    # V2, V3
    $m = Get-TraceMark $tracePath
    Select-At ($al.X + [int]($al.W / 2)) ($al.Y + [int]($al.H / 2))
    $sel = Grab -WaitFor $SELECT_DONE -Since $m
    $f = Get-Frame
    $g = Side-Gains $base $sel $f
    $results += Report ($g.R -ge $GLOW_GAIN) ("V2: Alerts glow gain right {0:N1} (over Headlines), top {1:N1}, bottom {2:N1}" -f $g.R, $g.T, $g.B)
    $inside = Changed $base $sel $f.X $f.Y ($f.X + $f.W) ($f.Y + $f.H)
    $results += Report ($inside -eq 0) ("V3: pointer off the strip: changed pixels inside Alerts {0} (no handle)" -f $inside)

    # V4: near the right edge, close to the top, far from the edge's middle handle point.
    $ex = $f.X + $f.W - 2; $ey = $f.Y + $NEAR_TOP
    [long]$packed = 0
    [GlowTest.Cursor]::GetCursorPos([ref]$packed) | Out-Null
    $pb = [BitConverter]::GetBytes($packed)
    $savedCursor = @{ X = [BitConverter]::ToInt32($pb, 0); Y = [BitConverter]::ToInt32($pb, 4) }
    $m = Get-TraceMark $tracePath
    Hover-At $ex $ey
    $hov = Grab -KeepPointer -WaitFor $HOVER_DONE -Since $m
    [GlowTest.Cursor]::SetCursorPos($savedCursor.X, $savedCursor.Y) | Out-Null
    $my = $f.Y + [int]($f.H / 2)
    $handlePx = Changed $base $hov ($f.X + $f.W - 10) ($my - 5) ($f.X + $f.W) ($my + 5)
    $results += Report ($handlePx -gt 0) ("V4: pointer near the right edge at y+{0}: handle pixels {1}" -f $NEAR_TOP, $handlePx)

    # V5
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $ex -Y0 $ey -X1 ($ex + $DRAG_BY) -Y1 $ey
    $after = (Get-Drawn "alerts").W
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd   # also waits out the width tween
    $undone = (Get-Drawn "alerts").W
    $results += Report (($after -eq $al.W + $DRAG_BY) -and ($undone -eq $al.W)) ("V5: drag from the edge's top part: width {0} -> {1}; after Undo {2}" -f $al.W, $after, $undone)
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
