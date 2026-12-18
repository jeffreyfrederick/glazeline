# ──────────────────────────────────────────────────────────────────────
# A zone's side handle reads clearly on a white item and on a black one.
#
# Runs on a temporary copy of tests/fixtures/data with one layout added ("Handle Contrast":
# a row of two 400 px Fixed zones, "white" with a solid #FFFFFF background gradient and
# "black" with a solid #000000 one; a role with no content, so no text; brand and clock
# hidden). Overlay off. For each zone: select it, grab the strip with the pointer away, then
# hover near its right edge (away from the edge's middle) and grab again. The handle is drawn inside the zone at the edge's
# middle; within that patch a pixel counts as contrasting when its luminance (Rec. 709 on
# the 0..1 sRGB values) differs from the same pixel before the hover by CONTRAST_MIN or more.
#   V1 — white zone: at least MIN_STRONG_PX contrasting pixels.
#   V2 — black zone: at least MIN_STRONG_PX contrasting pixels.
# Reads the zone-drawn, selection-frame and zone-rect test traces and waits on the "glow
# done" lines; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "handle_contrast"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$HANDLE_LEN    = 24    # the handle pill: 24 along the edge...
$HANDLE_THICK  = 6     # ...by 6 across it (kEditorSideHandleLength / Thickness)
$PATCH_PAD     = 4     # the patch searched reaches this far past the pill's ends and inward
$CONTRAST_MIN  = 0.6   # least luminance difference (0..1) that counts as contrasting
$MIN_STRONG_PX = 30    # contrasting pixels needed: over a fifth of the pill's 144
$DIFF_LEVEL    = 12    # a channel differing by more than this counts as drawn (mean shown)
$NEAR_TOP      = 6     # pointer this far below the top edge: near the edge, far from its middle
$GLOW_WAIT_MS  = 3000  # a glow fade (0.18 s at most) has written its "glow done" line
$SELECT_DONE = '^\[editor\] glow done which=select t=1$'
$HOVER_DONE  = '^\[editor\] glow done which=hover t=1$'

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
Add-Type -Namespace HandleContrast -Name Cursor -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
[System.Runtime.InteropServices.DllImport("user32.dll")] public static extern bool GetCursorPos(out long p);
'@
# A hover needs the real pointer over the window (a posted move alone is cleared at once by
# WM_MOUSELEAVE).
function Hover-At([int]$x, [int]$y) {
    $pt = New-Object SmokeP+POINT
    $pt.X = $x; $pt.Y = $y
    [SmokeP]::ClientToScreen($ctx.Hwnd, [ref]$pt) | Out-Null
    [HandleContrast.Cursor]::SetCursorPos($pt.X, $pt.Y) | Out-Null
    Move-To $x $y
}
# The strip as BGRA bytes: @{ X; Y; W; H; Stride; Bytes }, after the line matching $WaitFor
# written since trace mark $Since.
function Grab([string]$WaitFor, [long]$Since) {
    $null = Wait-Trace -TracePath $tracePath -Pattern $WaitFor -Since $Since -TimeoutMs $GLOW_WAIT_MS
    $r = Get-Root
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
function Luma($a, [int]$o) {
    return (0.2126 * $a.Bytes[$o + 2] + 0.7152 * $a.Bytes[$o + 1] + 0.0722 * $a.Bytes[$o]) / 255.0
}
# Over a client rect: contrasting pixels, and the mean and largest luminance difference of the
# pixels the hover changed.
function Contrast($a, $b, $x0, $y0, $x1, $y1) {
    $strong = 0; $changed = 0; $sum = 0.0; $max = 0.0
    for ($y = $y0; $y -lt $y1; ++$y) {
        for ($x = $x0; $x -lt $x1; ++$x) {
            $o = ($y - $a.Y) * $a.Stride + ($x - $a.X) * 4
            $d = [Math]::Abs((Luma $b $o) - (Luma $a $o))
            if ($d -ge $CONTRAST_MIN) { ++$strong }
            $drawn = $false
            for ($c = 0; $c -lt 3; ++$c) {
                if ([Math]::Abs([int]$a.Bytes[$o + $c] - [int]$b.Bytes[$o + $c]) -gt $DIFF_LEVEL) { $drawn = $true }
            }
            if ($drawn) { ++$changed; $sum += $d }
            if ($d -gt $max) { $max = $d }
        }
    }
    return @{ Strong = $strong; Changed = $changed; Mean = $(if ($changed) { $sum / $changed } else { 0.0 }); Max = $max }
}

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
$profileName = "Handle Contrast"
Set-Content (Join-Path $tmp "profiles\handle-contrast.json") @'
{
  "name": "Handle Contrast",
  "container_width": 1280,
  "container_height": 48,
  "zones": [
    { "role": "handle_blank", "id": "white", "layout_mode": "static" },
    { "role": "handle_blank", "id": "black", "layout_mode": "static" }
  ],
  "profile_layout": { "type": "row", "children": [ { "zone": "white", "row_width": 400 }, { "zone": "black", "row_width": 400 } ] },
  "chrome": { "brand": { "visible": false }, "clock": { "visible": false } },
  "effects": {
    "regions": {
      "white": { "background": { "enabled": true, "gradient": "linear(180,#FFFFFF 0%,#FFFFFF 100%)" } },
      "black": { "background": { "enabled": true, "gradient": "linear(180,#000000 0%,#000000 100%)" } }
    }
  }
}
'@ -NoNewline
Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

try {
$ctx = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 900 -NoOverlay
[long]$packed = 0
[HandleContrast.Cursor]::GetCursorPos([ref]$packed) | Out-Null
$pb = [BitConverter]::GetBytes($packed)
$savedCursor = @{ X = [BitConverter]::ToInt32($pb, 0); Y = [BitConverter]::ToInt32($pb, 4) }
try {
    $v = 1
    foreach ($zone in @("white", "black")) {
        $z = Get-Drawn $zone
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
        Sync-Editor -Hwnd $ctx.Hwnd
        Move-Off
        $m = Get-TraceMark $tracePath
        Click-At -Hwnd $ctx.Hwnd -X ($z.X + [int]($z.W / 2)) -Y ($z.Y + [int]($z.H / 2))
        Sync-Editor -Hwnd $ctx.Hwnd
        Move-Off
        $base = Grab $SELECT_DONE $m
        $f = Get-Frame
        $m = Get-TraceMark $tracePath
        Hover-At ($f.X + $f.W - 2) ($f.Y + $NEAR_TOP)
        $hov = Grab $HOVER_DONE $m
        [HandleContrast.Cursor]::SetCursorPos($savedCursor.X, $savedCursor.Y) | Out-Null
        $my = $f.Y + [int]($f.H / 2)
        $half = [int]($HANDLE_LEN / 2)
        $c = Contrast $base $hov ($f.X + $f.W - $HANDLE_THICK - $PATCH_PAD) ($my - $half - $PATCH_PAD) ($f.X + $f.W) ($my + $half + $PATCH_PAD)
        $results += Report ($c.Strong -ge $MIN_STRONG_PX) ("V{0}: {1} zone: contrasting pixels {2} (need {3}); changed {4}, mean luminance difference {5:N2}, largest {6:N2}" -f $v, $zone, $c.Strong, $MIN_STRONG_PX, $c.Changed, $c.Mean, $c.Max)
        Move-Off
        ++$v
    }
}
finally {
    [HandleContrast.Cursor]::SetCursorPos($savedCursor.X, $savedCursor.Y) | Out-Null
    Stop-Editor -Ctx $ctx
}
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
