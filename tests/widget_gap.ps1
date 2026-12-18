# ──────────────────────────────────────────────────────────────────────
# The widget's gap (brand.margin_right / clock.margin_left) is where content beside it comes
# to rest. Zone rects do not move; moving content still slides to the widget's edge.
#
# Works on a temporary copy of tests/fixtures/data (in tests/_runs) with layouts and a
# content file added; the fixtures themselves are not touched. Each layout is 1280 x 48,
# brand 168, clock 140, one Fill zone "wg_zone" on a plain dark background, shadows and
# the clock fade off (so nothing darkens or fades the text being measured).
#   "Gap Still"        a still slide "REST", aligned left; no margin_right (default 12).
#   "Gap Still Zero"   the same with brand.margin_right 0.
#   "Gap Ticker"       a short ticker slide "REST" (fits, never scrolls); default gap.
#   "Gap Ticker Zero"  the same with brand.margin_right 0.
#   "Gap Clock"        brand right, clock left, clock.margin_left 20, the still slide; the
#                      clock is the widget beside the zone now.
#   "Gap Moving"       a long ticker slide scrolling fast; default gap.
# Pixel columns are strip-relative; "first text column" = the leftmost column of the zone
# with a pixel brighter than TEXT_LEVELS.
#   V1 — The zone-rest trace: left = band_left + 12 with the default gap, band_left with 0;
#        the zone's compiled rect is the same in both (the gap moves no zone).
#   V2 — Still and ticker: the first text column with the default gap is exactly 12 px right
#        of the one with gap 0.
#   V3 — Gap Clock: rest left = band_left + 20, and the text starts 20 px further in than
#        Gap Still Zero's would from the same band edge.
#   V4 — Gap Moving: over several frames, text shows in the first 12 px beside the brand
#        (moving content still reaches the widget's edge).
# PNGs and traces go to tests\_runs\widget_gap\. Never clicks, never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "widget_gap"
$runDir  = Join-Path $PSScriptRoot "_runs\$scenarioName"
$results = @()

$STRIP_W       = 1280
$STRIP_H       = 48
$BRAND_WIDTH   = 168
$CLOCK_WIDTH   = 140
$DEFAULT_GAP   = 12
$CLOCK_GAP     = 20
$TEXT_LEVELS   = 128
$MOVING_FRAMES = 8
$FRAME_GAP_MS  = 120
$WM_COMMAND      = 0x0111
$CMD_TOGGLE_GRID = 10
$CMD_TOGGLE_GAPS = 11
$LAYOUT_WAIT_TRIES   = 150
$LAYOUT_WAIT_STEP_MS = 20    # poll interval (same 3 s in all)

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
New-Item -ItemType Directory -Path $runDir -Force | Out-Null

# Each layout uses its own role so one content file serves them all.
$long = ("WMWMWM " * 60).Trim()
Set-Content (Join-Path $tmp "content.gzl") @"
<zone id="wg_still"><group><slide mode="static"><text>REST</text></slide></group></zone>
<zone id="wg_ticker"><group><slide mode="ticker"><text>REST</text></slide></group></zone>
<zone id="wg_moving"><group><slide mode="ticker"><text>$long</text></slide></group></zone>
"@ -NoNewline

function Write-Layout([string]$file, [string]$name, [string]$role, [string]$mode,
                      [string]$brandExtra, [string]$clockExtra, [string]$brandSide, [string]$clockSide) {
    $modeKey = $(if ($mode) { ", `"layout_mode`": `"$mode`"" } else { "" })
    $json = @"
{
  "name": "$name",
  "container_width": $STRIP_W,
  "container_height": $STRIP_H,
  "brand": { "width": $BRAND_WIDTH$brandExtra },
  "clock": { "width": $CLOCK_WIDTH$clockExtra },
  "zones": [ { "role": "$role", "id": "wg_zone", "align": "left"$modeKey } ],
  "profile_layout": { "type": "row", "children": [ { "zone": "wg_zone", "flex": 1 } ] },
  "effects": { "regions": {
    "$role": { "background": { "enabled": true, "gradient": "#202020" } },
    "brand": { "shadow": { "enabled": false } },
    "clock": { "shadow": { "enabled": false }, "fade": { "enabled": false } }
  } },
  "animation_overrides": { "$role": { "scroll_delay": 0, "scroll_speed": 400 } },
  "brand_chrome": { "side": "$brandSide" },
  "clock_chrome": { "side": "$clockSide" }
}
"@
    Set-Content (Join-Path $tmp "profiles\$file") $json -NoNewline
}
$zeroGap = ", `"margin_right`": 0"
Write-Layout "gap-still.json"       "Gap Still"       "wg_still"  "static" ""       "" "left" "right"
Write-Layout "gap-still-zero.json"  "Gap Still Zero"  "wg_still"  "static" $zeroGap "" "left" "right"
Write-Layout "gap-ticker.json"      "Gap Ticker"      "wg_ticker" ""       ""       "" "left" "right"
Write-Layout "gap-ticker-zero.json" "Gap Ticker Zero" "wg_ticker" ""       $zeroGap "" "left" "right"
Write-Layout "gap-clock.json"       "Gap Clock"       "wg_still"  "static" "" ", `"margin_left`": $CLOCK_GAP" "right" "left"
Write-Layout "gap-moving.json"      "Gap Moving"      "wg_moving" ""       ""       "" "left" "right"

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

# Brightest value of each column of a PNG.
function Read-ColumnMax([string]$path) {
    $bmp = [System.Drawing.Bitmap]::new($path)
    try {
        $rect = [System.Drawing.Rectangle]::new(0, 0, $bmp.Width, $bmp.Height)
        $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly,
                              [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
        try {
            $stride = $data.Stride
            $bytes = New-Object byte[] ($stride * $bmp.Height)
            [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0, $bytes, 0, $bytes.Length)
        } finally { $bmp.UnlockBits($data) }
        $max = New-Object double[] $bmp.Width
        for ($y = 0; $y -lt $bmp.Height; ++$y) {
            $o = $y * $stride
            for ($x = 0; $x -lt $bmp.Width; ++$x) {
                $p = $o + 4 * $x
                $v = ($bytes[$p] + $bytes[$p + 1] + $bytes[$p + 2]) / 3.0
                if ($v -gt $max[$x]) { $max[$x] = $v }
            }
        }
        return ,$max
    } finally { $bmp.Dispose() }
}

# Boots a layout; returns @{ Rest; Zone; FirstText; Frames } (FirstText strip-relative,
# from the first capture; Frames = column maxima of every capture).
function Measure-Layout([string]$name, [int]$frames) {
    $slug = ($name -replace '[^A-Za-z0-9]+', '_').Trim('_')
    $tracePath = Join-Path $runDir "$slug.log"
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$name`"}" -NoNewline
    $ctx = Boot-Editor -ProfileName $name -TracePath $tracePath -WindowW 1920 -WindowH 600 -NoOverlay
    $out = @{ Rest = $null; Zone = $null; Band = $null; FirstText = -1; Frames = @() }
    try {
        $layout = $null
        for ($t = 0; $t -lt $LAYOUT_WAIT_TRIES; ++$t) {
            Start-Sleep -Milliseconds $LAYOUT_WAIT_STEP_MS   # poll interval
            $layout = Get-StripLayout -TracePath $tracePath
            if ($layout -and @($layout.Zones | Where-Object { $_.Leaf -and $_.Drawn }).Count -gt 0) { break }
        }
        $root = $(if ($layout) { $layout.Zones | Where-Object { $_.Idx -eq 0 } | Select-Object -First 1 })
        $zone = $(if ($layout) { $layout.Zones | Where-Object { $_.Zone -eq "wg_zone" -and $_.Leaf } | Select-Object -First 1 })
        if ($null -eq $root -or $null -eq $zone) { return $out }
        $out.Zone = $zone
        $rest = Select-String -Path $tracePath -Pattern 'zone-rest zone="wg_zone" left=(-?\d+) right=(-?\d+) band_left=(-?\d+) band_right=(-?\d+)' |
                Select-Object -Last 1
        if ($rest) {
            $g = $rest.Matches[0].Groups
            $out.Rest = @{ Left = [int]$g[1].Value; Right = [int]$g[2].Value; BandL = [int]$g[3].Value; BandR = [int]$g[4].Value }
        }
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]0,
                               (MakeLParam ($root.X + 8) ($root.Y + $root.H + 160))) | Out-Null
        foreach ($cmd in @($CMD_TOGGLE_GRID, $CMD_TOGGLE_GAPS)) {
            [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
        }
        Sync-Editor -Hwnd $ctx.Hwnd
        # The zone's own columns only (strip-relative x = zone x - strip x + i).
        $zx = $zone.X - $root.X
        $rect = @{ X = $zone.X; Y = $zone.Y; W = $zone.W; H = $zone.H }
        for ($f = 1; $f -le $frames; ++$f) {
            $png = Join-Path $runDir "$slug.$f.png"
            Capture-Rect -Hwnd $ctx.Hwnd -Rect $rect -OutPath $png | Out-Null
            $cols = Read-ColumnMax $png
            $out.Frames += ,$cols
            if ($f -eq 1) {
                for ($x = 0; $x -lt $cols.Length; ++$x) { if ($cols[$x] -gt $TEXT_LEVELS) { $out.FirstText = $zx + $x; break } }
            }
            if ($f -lt $frames) { Start-Sleep -Milliseconds $FRAME_GAP_MS }   # capture window
        }
        $out.ZoneX = $zx
    }
    finally { Stop-Editor -Ctx $ctx }
    return $out
}

function Fmt-Rest($r) {
    if ($null -eq $r) { return "(none)" }
    return ("left {0} right {1} band {2}..{3}" -f $r.Left, $r.Right, $r.BandL, $r.BandR)
}

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp
try {
    foreach ($pair in @(@("Gap Still", "Gap Still Zero"), @("Gap Ticker", "Gap Ticker Zero"))) {
        Write-Host ("-- {0} / {1}" -f $pair[0], $pair[1])
        $a = Measure-Layout $pair[0] 1
        $z = Measure-Layout $pair[1] 1
        # V1
        $results += Report (($null -ne $a.Rest) -and $a.Rest.Left -eq $a.Rest.BandL + $DEFAULT_GAP) `
            ("{0} V1: rest {1} (want left = band left + {2})" -f $pair[0], (Fmt-Rest $a.Rest), $DEFAULT_GAP)
        $results += Report (($null -ne $z.Rest) -and $z.Rest.Left -eq $z.Rest.BandL) `
            ("{0} V1: rest {1} (want left = band left)" -f $pair[1], (Fmt-Rest $z.Rest))
        $sameZone = ($null -ne $a.Zone) -and ($null -ne $z.Zone) -and $a.Zone.X -eq $z.Zone.X -and $a.Zone.W -eq $z.Zone.W
        $results += Report $sameZone ("{0} V1: the zone does not move ({1}+{2} vs {3}+{4})" -f $pair[0],
            $a.Zone.X, $a.Zone.W, $z.Zone.X, $z.Zone.W)
        # V2
        $ok = ($a.FirstText -ge 0) -and ($z.FirstText -ge 0) -and ($a.FirstText - $z.FirstText -eq $DEFAULT_GAP)
        $results += Report $ok ("{0} V2: first text column {1} vs {2} with gap 0 (want {3} apart)" -f $pair[0],
            $a.FirstText, $z.FirstText, $DEFAULT_GAP)
        if ($pair[0] -eq "Gap Still") { $stillZero = $z }
    }

    Write-Host "-- Gap Clock"
    $k = Measure-Layout "Gap Clock" 1
    $results += Report (($null -ne $k.Rest) -and $k.Rest.Left -eq $k.Rest.BandL + $CLOCK_GAP) `
        ("Gap Clock V3: rest {0} (want left = band left + {1})" -f (Fmt-Rest $k.Rest), $CLOCK_GAP)
    # Same text, same left alignment: its offset from the band edge grows by exactly the gap.
    $ok = ($k.FirstText -ge 0) -and ($null -ne $stillZero) -and ($stillZero.FirstText -ge 0) -and
          (($k.FirstText - $k.Rest.BandL) - ($stillZero.FirstText - $stillZero.Rest.BandL) -eq $CLOCK_GAP)
    $results += Report $ok ("Gap Clock V3: text starts {0} px from the band edge (gap 0 layout: {1})" -f `
        ($k.FirstText - $k.Rest.BandL), ($stillZero.FirstText - $stillZero.Rest.BandL))

    Write-Host "-- Gap Moving"
    $m = Measure-Layout "Gap Moving" $MOVING_FRAMES
    $seen = $false
    foreach ($cols in $m.Frames) {
        for ($i = 0; $i -lt $DEFAULT_GAP; ++$i) { if ($cols[$i] -gt $TEXT_LEVELS) { $seen = $true } }
    }
    $results += Report $seen ("Gap Moving V4: moving text shows in the {0} px beside the brand in at least one of {1} frames" -f `
        $DEFAULT_GAP, $MOVING_FRAMES)
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
