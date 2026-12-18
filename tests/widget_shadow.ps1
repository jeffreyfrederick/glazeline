# ──────────────────────────────────────────────────────────────────────
# The brand and the clock each cast a real shadow over the content beside them: an eased
# black fade, at the shadow's strength at the widget's inner edge and nothing at its width.
#
# Works on a temporary copy of tests/fixtures/data (in tests/_runs) with four layouts and a
# content file added; the fixtures themselves are not touched. Each layout is 1280 x 48,
# brand 168, clock 140, one Fill ticker zone "wsh_zone" on a plain #808080 background,
# scrolling a long line of white capitals fast with no delay.
#   "Shadow Default"  no shadow keys: brand_chrome.shadow_width 12 (strength 0.95) carries
#                     over; the clock casts none (clock_chrome.fade_width 96 carries into the
#                     clock FADE instead, which thins the text and leaves the background).
#   "Shadow Key"      effects.regions.brand.shadow {width 24, alpha 0.5},
#                     effects.regions.clock.shadow {width 48, alpha 0.6}.
#   "Shadow Off"      both shadows enabled false.
#   "Shadow Flipped"  defaults, brand on the right, clock on the left.
# Brightness is the mean of R, G and B (0..255). Background rows: the top and bottom
# BAND_ROWS rows inside the strip (the text is vertically centered and never reaches them).
#   V1 — Each shadow on the background follows plain * (1 - alpha * (1 - smoothstep(d / w)))
#        at every column within its width (d = distance of the column's center from the
#        widget's edge), to within FORMULA_LEVELS.
#   V2 — Just past the width the background is plain again (within REACH_LEVELS).
#   V3 — Shadow Off: the columns beside each widget are plain. Shadow Default and Flipped:
#        the columns beside the clock are plain (no clock shadow without its key).
#   V4 — Shadow Default: over several frames, the column next to the clock never shows
#        anything brighter than the plain background + GONE_LEVELS on any row (the clock
#        fade has thinned the scrolling text to nothing there), while the text does show in
#        the middle of the zone.
# PNGs and traces go to tests\_runs\widget_shadow\. Never clicks, never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "widget_shadow"
$runDir  = Join-Path $PSScriptRoot "_runs\$scenarioName"
$results = @()

$STRIP_W     = 1280
$STRIP_H     = 48
$BRAND_WIDTH = 168
$CLOCK_WIDTH = 140
$PLAIN_HEX   = "#808080"

# Background rows: skip the outermost row (it can carry a border), then BAND_ROWS rows.
$EDGE_SKIP = 1
$BAND_ROWS = 4
# The gradient is 17 straight segments of a smoothstep and 8-bit rounding: a few levels.
$FORMULA_LEVELS = 4
$REACH_LEVELS   = 1
$GONE_LEVELS    = 3
# The text is white: somewhere in the zone's middle it must be at least this bright.
$TEXT_LEVELS    = 200
$FRAMES       = 5
$FRAME_GAP_MS = 150
# WM_COMMAND ids of the tool row's Grid and Gaps toggles (main.cpp, Editor_DispatchMenuCmd).
$WM_COMMAND      = 0x0111
$CMD_TOGGLE_GRID = 10
$CMD_TOGGLE_GAPS = 11
$LAYOUT_WAIT_TRIES   = 60
$LAYOUT_WAIT_STEP_MS = 50    # poll interval

# Carried-over defaults and the key values the layouts use.
$BRAND_CARRY = @{ W = 12; A = 0.95 }
$CLOCK_FADE  = 96   # clock_chrome.fade_width: carried into the clock fade, not a shadow
$BRAND_KEY   = @{ W = 24; A = 0.5 }
$CLOCK_KEY   = @{ W = 48; A = 0.6 }

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
New-Item -ItemType Directory -Path $runDir -Force | Out-Null

$line = ("WMWMWM " * 60).Trim()
Set-Content (Join-Path $tmp "content.gzl") @"
<zone id="wsh_zone">
  <group>
    <slide mode="ticker">
      <text>$line</text>
    </slide>
  </group>
</zone>
"@ -NoNewline

function Write-Layout([string]$file, [string]$name, [string]$brandSide, [string]$clockSide, [string]$shadowKeys) {
    $json = @"
{
  "name": "$name",
  "container_width": $STRIP_W,
  "container_height": $STRIP_H,
  "brand": { "width": $BRAND_WIDTH },
  "clock": { "width": $CLOCK_WIDTH },
  "zones": [ { "role": "wsh_zone", "id": "wsh_zone" } ],
  "profile_layout": { "type": "row", "children": [ { "zone": "wsh_zone", "flex": 1 } ] },
  "effects": { "regions": {
    "wsh_zone": { "background": { "enabled": true, "gradient": "$PLAIN_HEX" } }$shadowKeys
  } },
  "animation_overrides": { "wsh_zone": { "scroll_delay": 0, "scroll_speed": 400 } },
  "brand_chrome": { "side": "$brandSide", "shadow_width": $($BRAND_CARRY.W) },
  "clock_chrome": { "side": "$clockSide", "fade_width": $CLOCK_FADE }
}
"@
    Set-Content (Join-Path $tmp "profiles\$file") $json -NoNewline
}
$keyBlock = ",`n    `"brand`": { `"shadow`": { `"enabled`": true, `"width`": $($BRAND_KEY.W), `"alpha`": $($BRAND_KEY.A) } }," +
            "`n    `"clock`": { `"shadow`": { `"enabled`": true, `"width`": $($CLOCK_KEY.W), `"alpha`": $($CLOCK_KEY.A) } }"
$offBlock = ",`n    `"brand`": { `"shadow`": { `"enabled`": false } }," +
            "`n    `"clock`": { `"shadow`": { `"enabled`": false } }"
Write-Layout "shadow-default.json" "Shadow Default" "left"  "right" ""
Write-Layout "shadow-key.json"     "Shadow Key"     "left"  "right" $keyBlock
Write-Layout "shadow-off.json"     "Shadow Off"     "left"  "right" $offBlock
Write-Layout "shadow-flipped.json" "Shadow Flipped" "right" "left"  ""

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

# Brightness of every row of a PNG: @{ W; H; Rows = @{ y = double[] } }.
function Read-Rows([string]$path) {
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
        $out = @{}
        for ($y = 0; $y -lt $bmp.Height; ++$y) {
            $v = New-Object double[] $bmp.Width
            $o = $y * $stride
            for ($x = 0; $x -lt $bmp.Width; ++$x) {
                $p = $o + 4 * $x
                $v[$x] = ($bytes[$p] + $bytes[$p + 1] + $bytes[$p + 2]) / 3.0
            }
            $out[$y] = $v
        }
        return @{ W = $bmp.Width; H = $bmp.Height; Rows = $out }
    } finally { $bmp.Dispose() }
}

function Get-RowMean($img, [int[]]$rows) {
    $prof = New-Object double[] $img.W
    for ($x = 0; $x -lt $img.W; ++$x) {
        $s = 0.0
        foreach ($ry in $rows) { $s += $img.Rows[$ry][$x] }
        $prof[$x] = $s / $rows.Count
    }
    return ,$prof
}

function Smoothstep([double]$t) {
    $t = [Math]::Min(1.0, [Math]::Max(0.0, $t))
    return $t * $t * (3.0 - 2.0 * $t)
}

# V1 + V2 for one shadow on one background profile. $edgeX: the strip-relative column
# boundary at the widget's inner edge; $dir +1 when the shadow runs right, -1 left.
function Test-Shadow([string]$label, [double[]]$prof, [int]$edgeX, [int]$dir, [double]$w, [double]$a, [double]$plain) {
    $worst = 0.0; $worstX = -1
    for ($i = 0; $i -lt [int]$w; ++$i) {
        $x = $(if ($dir -gt 0) { $edgeX + $i } else { $edgeX - 1 - $i })
        $want = $plain * (1.0 - $a * (1.0 - (Smoothstep (($i + 0.5) / $w))))
        $d = [Math]::Abs($prof[$x] - $want)
        if ($d -gt $worst) { $worst = $d; $worstX = $x }
    }
    $ok1 = Report ($worst -le $FORMULA_LEVELS) `
        ("{0} V1: eased, width {1}, strength {2}: worst |d| {3:N2} at x {4} (<= {5})" -f $label, $w, $a, $worst, $worstX, $FORMULA_LEVELS)
    $px = $(if ($dir -gt 0) { $edgeX + [int]$w } else { $edgeX - 1 - [int]$w })
    $reach = [Math]::Abs($prof[$px] - $plain)
    $ok2 = Report ($reach -le $REACH_LEVELS) `
        ("{0} V2: plain again at x {1}: {2:N2} vs {3:N2}" -f $label, $px, $prof[$px], $plain)
    return @($ok1, $ok2)
}

$cases = @(
    @{ Name = "Shadow Default"; Brand = $BRAND_CARRY; Clock = $null; CheckText = $true }
    @{ Name = "Shadow Key";     Brand = $BRAND_KEY;   Clock = $CLOCK_KEY }
    @{ Name = "Shadow Off";     Off = $true }
    @{ Name = "Shadow Flipped"; Brand = $BRAND_CARRY; Clock = $null }
)

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp
try {
    foreach ($c in $cases) {
        $name = $c.Name
        $slug = ($name -replace '[^A-Za-z0-9]+', '_').Trim('_')
        $tracePath = Join-Path $runDir "$slug.log"
        Write-Host "-- $name"
        Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$name`"}" -NoNewline
        $ctx = Boot-Editor -ProfileName $name -TracePath $tracePath -WindowW 1920 -WindowH 600 -NoOverlay
        try {
            $layout = $null
            for ($t = 0; $t -lt $LAYOUT_WAIT_TRIES; ++$t) {
                Start-Sleep -Milliseconds $LAYOUT_WAIT_STEP_MS
                $layout = Get-StripLayout -TracePath $tracePath
                if ($layout -and $layout.Zones.Count -gt 0 -and $layout.Brand -and $layout.Clock) { break }
            }
            $root = $(if ($layout) { $layout.Zones | Where-Object { $_.Idx -eq 0 } | Select-Object -First 1 })
            if ($null -eq $root -or $null -eq $layout.Brand -or $null -eq $layout.Clock) {
                $results += Report $false "${name}: no strip / brand / clock in the trace"
                continue
            }
            $strip = @{ X = $root.X; Y = $root.Y; W = $root.W; H = $root.H }
            $b = $layout.Brand; $k = $layout.Clock
            $bL = $b.X - $strip.X; $bR = $bL + $b.W
            $kL = $k.X - $strip.X; $kR = $kL + $k.W
            $brandOnLeft = $bL -lt $STRIP_W / 2
            $clockOnLeft = $kL -lt $STRIP_W / 2

            [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]0,
                                   (MakeLParam ($strip.X + 8) ($strip.Y + $strip.H + 160))) | Out-Null
            foreach ($cmd in @($CMD_TOGGLE_GRID, $CMD_TOGGLE_GAPS)) {
                [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
            }
            Sync-Editor -Hwnd $ctx.Hwnd

            $topRows    = @($EDGE_SKIP..($EDGE_SKIP + $BAND_ROWS - 1))
            $bottomRows = @(($strip.H - $EDGE_SKIP - $BAND_ROWS)..($strip.H - $EDGE_SKIP - 1))
            $allRows    = @(0..($strip.H - 1))
            $clockEdgeCol = $(if ($clockOnLeft) { $kR } else { $kL - 1 })
            $brightestAtClock = 0.0; $brightestText = 0.0; $plainLevel = 0.0
            $midL = [int](($STRIP_W) / 2 - 100); $midR = [int](($STRIP_W) / 2 + 100)

            for ($f = 1; $f -le $FRAMES; ++$f) {
                $png = Join-Path $runDir "$slug.$f.png"
                Capture-Rect -Hwnd $ctx.Hwnd -Rect $strip -OutPath $png
                $img = Read-Rows $png
                foreach ($ry in $allRows) {
                    $brightestAtClock = [Math]::Max($brightestAtClock, $img.Rows[$ry][$clockEdgeCol])
                    for ($x = $midL; $x -le $midR; ++$x) { $brightestText = [Math]::Max($brightestText, $img.Rows[$ry][$x]) }
                }
                if ($f -gt 1) { if ($f -lt $FRAMES) { Start-Sleep -Milliseconds $FRAME_GAP_MS }; continue }   # capture window

                foreach ($band in @(@{ N = "top"; R = $topRows }, @{ N = "bottom"; R = $bottomRows })) {
                    $prof  = Get-RowMean $img $band.R
                    # Plain background: the middle of the band, far from both widgets.
                    $plain = 0.0; for ($x = $midL; $x -le $midR; ++$x) { $plain += $prof[$x] }; $plain /= ($midR - $midL + 1)
                    $tag = "{0} ({1})" -f $name, $band.N
                    $bEdge = $(if ($brandOnLeft) { $bR } else { $bL }); $bDir = $(if ($brandOnLeft) { 1 } else { -1 })
                    $kEdge = $(if ($clockOnLeft) { $kR } else { $kL }); $kDir = $(if ($clockOnLeft) { 1 } else { -1 })
                    if ($c.Off) {
                        # V3
                        $bCol = $(if ($bDir -gt 0) { $bEdge } else { $bEdge - 1 })
                        $kCol = $(if ($kDir -gt 0) { $kEdge } else { $kEdge - 1 })
                        $results += Report ([Math]::Abs($prof[$bCol] - $plain) -le $REACH_LEVELS) `
                            ("{0} V3: brand shadow off: x {1} {2:N2} vs plain {3:N2}" -f $tag, $bCol, $prof[$bCol], $plain)
                        $results += Report ([Math]::Abs($prof[$kCol] - $plain) -le $REACH_LEVELS) `
                            ("{0} V3: clock shadow off: x {1} {2:N2} vs plain {3:N2}" -f $tag, $kCol, $prof[$kCol], $plain)
                    } else {
                        $results += Test-Shadow ("{0} brand shadow" -f $tag) $prof $bEdge $bDir $c.Brand.W $c.Brand.A $plain
                        if ($c.Clock) {
                            $results += Test-Shadow ("{0} clock shadow" -f $tag) $prof $kEdge $kDir $c.Clock.W $c.Clock.A $plain
                        } else {
                            # V3: no clock shadow without its key.
                            $kCol = $(if ($kDir -gt 0) { $kEdge } else { $kEdge - 1 })
                            $results += Report ([Math]::Abs($prof[$kCol] - $plain) -le $REACH_LEVELS) `
                                ("{0} V3: no clock shadow by default: x {1} {2:N2} vs plain {3:N2}" -f $tag, $kCol, $prof[$kCol], $plain)
                            if ($band.N -eq "top") { $plainLevel = $plain }
                        }
                    }
                }
                Start-Sleep -Milliseconds $FRAME_GAP_MS   # capture window
            }

            # V4
            if ($c.CheckText) {
                $results += Report ($brightestText -ge $TEXT_LEVELS) `
                    ("{0} V4: the text shows mid-zone (brightest {1:N1} >= {2})" -f $name, $brightestText, $TEXT_LEVELS)
                $results += Report ($brightestAtClock -le $plainLevel + $GONE_LEVELS) `
                    ("{0} V4: no text at the clock's edge (x {1}, brightest {2:N1} <= plain {3:N1} + {4})" -f $name, $clockEdgeCol, $brightestAtClock, $plainLevel, $GONE_LEVELS)
            }
        }
        finally { Stop-Editor -Ctx $ctx }
    }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
