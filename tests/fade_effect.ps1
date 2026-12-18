# ──────────────────────────────────────────────────────────────────────
# Fade on the strip: a zone's content thins out to nothing toward its edges, the content
# beside the clock thins out toward the clock, and the background stays as it is. The clock
# casts no shadow unless its key is set. The brand overlay paints over the brand's text.
#
# Works on a temporary copy of tests/fixtures/data (in tests/_runs) with layouts and a
# content file added; the fixtures themselves are not touched. Each layout is 1280 x 48,
# brand 168 (left), clock 140 (right), one Fill ticker zone "fx_zone" on a plain #202020
# background, scrolling a long line of white capitals fast with no delay. The brand shadow
# is off in every layout so the background beside the brand is plain.
#   "Fade Both"      effects.regions.fx_zone.fade {side both, width 96}; clock fade off.
#   "Fade Clock"     no fade keys: clock_chrome.fade_width 96 carries into the clock fade.
#   "Brand Plain"    as Fade Clock.
#   "Brand Overlay"  effects.regions.brand.overlay: black, opacity 1.
# Brightness is the mean of R, G and B (0..255). Background rows: the top and bottom
# BAND_ROWS rows inside the strip (the text never reaches them). Text envelope: per column,
# the brightest any row gets over FRAMES frames, less the plain background.
#   E1 — Fade Both: the background rows are plain across the whole zone, edges included.
#   E2 — Fade Both: the text envelope is ~0 in the zone's first and last column, about half
#        (eased: smoothstep(0.5) = 0.5) half a width in, full a width in, at both ends.
#   E3 — Fade Both: the envelope never drops by more than STEP_LEVELS from one 8-px step to
#        the next going inward (no hard edge).
#   E4 — Fade Clock: the background rows are plain up to the clock (no clock shadow); the
#        text envelope is ~0 at the clock's edge, about half 48 px out, full 96 px out, and
#        rises without a hard edge.
#   E5 — Brand Overlay: nothing in the brand panel is brighter than GONE_LEVELS, while in
#        Brand Plain its text is at least TEXT_LEVELS bright.
# PNGs and traces go to tests\_runs\fade_effect\. Never clicks, never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "fade_effect"
$runDir  = Join-Path $PSScriptRoot "_runs\$scenarioName"
$results = @()

$STRIP_W     = 1280
$STRIP_H     = 48
$BRAND_WIDTH = 168
$CLOCK_WIDTH = 140
$PLAIN_HEX   = "#202020"
$FADE_W      = 96

$EDGE_SKIP   = 1
$BAND_ROWS   = 4
$REACH_LEVELS = 1      # background "plain": within this of the zone's middle
$GONE_LEVELS  = 3      # text "gone": envelope at most this
$HALF_LO      = 0.25   # half-way envelope, as a share of the full envelope
$HALF_HI      = 0.75
$FULL_SHARE   = 0.85   # a width in: at least this share of the full envelope
$STEP_LEVELS  = 12     # E3/E4: the largest drop allowed between 8-px steps going inward
$STEP_PX      = 8
$TEXT_LEVELS  = 200
$FRAMES       = 12
$FRAME_GAP_MS = 110
$WM_COMMAND      = 0x0111
$CMD_TOGGLE_GRID = 10
$CMD_TOGGLE_GAPS = 11
$LAYOUT_WAIT_TRIES   = 150
$LAYOUT_WAIT_STEP_MS = 20    # poll interval

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
New-Item -ItemType Directory -Path $runDir -Force | Out-Null

$line = ("WMWMWM " * 60).Trim()
Set-Content (Join-Path $tmp "content.gzl") @"
<zone id="fx_zone">
  <group>
    <slide mode="ticker">
      <text>$line</text>
    </slide>
  </group>
</zone>
"@ -NoNewline

function Write-Layout([string]$file, [string]$name, [hashtable]$extra) {
    $json = @"
{
  "name": "$name",
  "container_width": $STRIP_W,
  "container_height": $STRIP_H,
  "brand": { "width": $BRAND_WIDTH },
  "clock": { "width": $CLOCK_WIDTH },
  "zones": [ { "role": "fx_zone", "id": "fx_zone" } ],
  "profile_layout": { "type": "row", "children": [ { "zone": "fx_zone", "flex": 1 } ] },
  "effects": { "regions": {
    "fx_zone": { "background": { "enabled": true, "gradient": "$PLAIN_HEX" }$($extra.Zone) },
    "brand": { "shadow": { "enabled": false }$($extra.Brand) }$($extra.Clock)
  } },
  "animation_overrides": { "fx_zone": { "scroll_delay": 0, "scroll_speed": 400 } },
  "brand_chrome": { "shadow_width": 12 },
  "clock_chrome": { "fade_width": $FADE_W }
}
"@
    Set-Content (Join-Path $tmp "profiles\$file") $json -NoNewline
}
Write-Layout "fx-both.json"    "Fade Both"     @{ Zone = ", `"fade`": { `"side`": `"both`", `"width`": $FADE_W }"
                                                  Clock = ",`n    `"clock`": { `"fade`": { `"enabled`": false } }" }
Write-Layout "fx-clock.json"   "Fade Clock"    @{}
Write-Layout "fx-brand.json"   "Brand Plain"   @{}
Write-Layout "fx-overlay.json" "Brand Overlay" @{ Brand = ", `"overlay`": { `"enabled`": true, `"gradient`": `"linear(180,#000000 0%,#000000 100%)`", `"opacity`": 1 }" }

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

# One fade on the text envelope. $edgeX: the first column past the content (the zone's or
# clock's edge); $dir: +1 when the content lies to the right of it, -1 to the left.
function Test-Ramp([string]$label, [double[]]$env, [int]$edgeX, [int]$dir, [double]$full) {
    $col = { param($d) if ($dir -gt 0) { $edgeX + $d } else { $edgeX - 1 - $d } }
    $atEdge = $env[(& $col 0)]
    $half   = $env[(& $col ([int]($FADE_W / 2)))]
    $in     = $env[(& $col ($FADE_W + 2))]
    $r = @()
    $r += Report ($atEdge -le $GONE_LEVELS) ("{0}: gone at the edge (x {1}: {2:N1} <= {3})" -f $label, (& $col 0), $atEdge, $GONE_LEVELS)
    $r += Report (($half -ge $HALF_LO * $full) -and ($half -le $HALF_HI * $full)) `
        ("{0}: about half {1} px in ({2:N1} of {3:N1})" -f $label, [int]($FADE_W / 2), $half, $full)
    $r += Report ($in -ge $FULL_SHARE * $full) ("{0}: full a width in ({1:N1} of {2:N1})" -f $label, $in, $full)
    $worst = 0.0; $prev = $atEdge; $steps = @()
    for ($d = $STEP_PX; $d -le $FADE_W; $d += $STEP_PX) {
        $v = $env[(& $col $d)]; $steps += [int][Math]::Round($v)
        $worst = [Math]::Max($worst, $prev - $v); $prev = $v
    }
    $r += Report ($worst -le $STEP_LEVELS) ("{0}: rises inward without a hard edge (worst drop {1:N1} <= {2}; every {3} px: {4})" -f `
                  $label, $worst, $STEP_LEVELS, $STEP_PX, ($steps -join ","))
    return $r
}

$cases = @("Fade Both", "Fade Clock", "Brand Plain", "Brand Overlay")
$brandPlainMax = -1.0; $brandOverlayMax = -1.0

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp
try {
    foreach ($name in $cases) {
        $slug = ($name -replace '[^A-Za-z0-9]+', '_').Trim('_')
        $tracePath = Join-Path $runDir "$slug.log"
        Write-Host "-- $name"
        Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$name`"}" -NoNewline
        $ctx = Boot-Editor -ProfileName $name -TracePath $tracePath -WindowW 1920 -WindowH 600 -NoOverlay
        try {
            $layout = $null
            for ($t = 0; $t -lt $LAYOUT_WAIT_TRIES; ++$t) {
                Start-Sleep -Milliseconds $LAYOUT_WAIT_STEP_MS   # poll interval
                $layout = Get-StripLayout -TracePath $tracePath
                if ($layout -and $layout.Zones.Count -gt 0 -and $layout.Brand -and $layout.Clock) { break }
            }
            $root = $(if ($layout) { $layout.Zones | Where-Object { $_.Idx -eq 0 } | Select-Object -First 1 })
            if ($null -eq $root -or $null -eq $layout.Brand -or $null -eq $layout.Clock) {
                $results += Report $false "${name}: no strip / brand / clock in the trace"
                continue
            }
            $strip = @{ X = $root.X; Y = $root.Y; W = $root.W; H = $root.H }
            $bL = $layout.Brand.X - $strip.X; $bR = $bL + $layout.Brand.W
            $kL = $layout.Clock.X - $strip.X
            [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]0,
                                   (MakeLParam ($strip.X + 8) ($strip.Y + $strip.H + 160))) | Out-Null
            foreach ($cmd in @($CMD_TOGGLE_GRID, $CMD_TOGGLE_GAPS)) {
                [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
            }
            Sync-Editor -Hwnd $ctx.Hwnd

            $bandRows = @($EDGE_SKIP..($EDGE_SKIP + $BAND_ROWS - 1)) +
                        @(($strip.H - $EDGE_SKIP - $BAND_ROWS)..($strip.H - $EDGE_SKIP - 1))
            $maxEnv = New-Object double[] $STRIP_W
            $bgProf = $null; $brandMax = 0.0
            for ($f = 1; $f -le $FRAMES; ++$f) {
                $png = Join-Path $runDir "$slug.$f.png"
                Capture-Rect -Hwnd $ctx.Hwnd -Rect $strip -OutPath $png
                $img = Read-Rows $png
                if ($f -eq 1) { $bgProf = Get-RowMean $img $bandRows }
                for ($y = 0; $y -lt $img.H; ++$y) {
                    $row = $img.Rows[$y]
                    for ($x = 0; $x -lt $STRIP_W; ++$x) { if ($row[$x] -gt $maxEnv[$x]) { $maxEnv[$x] = $row[$x] } }
                    for ($x = $bL; $x -lt $bR; ++$x) { $brandMax = [Math]::Max($brandMax, $row[$x]) }
                }
                Start-Sleep -Milliseconds $FRAME_GAP_MS   # capture window
            }
            $midL = [int]($STRIP_W / 2 - 100); $midR = [int]($STRIP_W / 2 + 100)
            $plain = 0.0; for ($x = $midL; $x -le $midR; ++$x) { $plain += $bgProf[$x] }; $plain /= ($midR - $midL + 1)
            $env = New-Object double[] $STRIP_W
            for ($x = 0; $x -lt $STRIP_W; ++$x) { $env[$x] = [Math]::Max(0.0, $maxEnv[$x] - $plain) }
            $full = 0.0; for ($x = $midL; $x -le $midR; ++$x) { $full = [Math]::Max($full, $env[$x]) }

            if ($name -eq "Fade Both" -or $name -eq "Fade Clock") {
                # E1 / E4 background: plain from the zone's left edge to the clock.
                $worst = 0.0; $worstX = -1
                for ($x = $bR; $x -lt $kL; ++$x) {
                    $d = [Math]::Abs($bgProf[$x] - $plain); if ($d -gt $worst) { $worst = $d; $worstX = $x }
                }
                $tag = $(if ($name -eq "Fade Both") { "E1" } else { "E4" })
                $results += Report ($worst -le $REACH_LEVELS) `
                    ("{0} {1}: background plain from x {2} to the clock at {3} (worst |d| {4:N2} at x {5})" -f $tag, $name, $bR, $kL, $worst, $worstX)
                $results += Report ($full -ge $TEXT_LEVELS - $plain) ("{0} {1}: text shows mid-zone (envelope {2:N1})" -f $tag, $name, $full)
            }
            if ($name -eq "Fade Both") {
                $results += Test-Ramp "E2/E3 Fade Both, left end"  $env $bR  1 $full
                $results += Test-Ramp "E2/E3 Fade Both, right end" $env $kL -1 $full
            }
            if ($name -eq "Fade Clock") {
                $results += Test-Ramp "E4 Fade Clock, at the clock" $env $kL -1 $full
            }
            if ($name -eq "Brand Plain")   { $brandPlainMax   = $brandMax }
            if ($name -eq "Brand Overlay") { $brandOverlayMax = $brandMax }
        }
        finally { Stop-Editor -Ctx $ctx }
    }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$results += Report ($brandPlainMax -ge $TEXT_LEVELS) ("E5 Brand Plain: the brand's text shows (brightest {0:N1} >= {1})" -f $brandPlainMax, $TEXT_LEVELS)
$results += Report (($brandOverlayMax -ge 0) -and ($brandOverlayMax -le $GONE_LEVELS)) `
    ("E5 Brand Overlay: the overlay covers the brand's text (brightest {0:N1} <= {1})" -f $brandOverlayMax, $GONE_LEVELS)

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
