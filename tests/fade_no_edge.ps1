# ──────────────────────────────────────────────────────────────────────
# Zone seams and the brand and clock shadows leave no visible edge.
#
# Boots each layout in the editor at 100% (no fit) with Overlay off, captures the strip a
# few times 300 ms apart and reads pixel columns. Brightness is the mean of R, G and B,
# 0..255 ("levels"). Seams and the reach check use rows without text: the top and bottom
# BAND_ROWS rows inside the strip (scrolling text is vertically centered). Each frame must
# pass:
#   V0 — The canvas is at 100% and Overlay is off (trace pixels == screen pixels).
#   V1 — At every seam (a shared edge of two leaf zones, the brand's right edge, the
#        clock's left edge), on every band row: no column within SEAM_REACH px differs
#        from BOTH of its neighbors by more than LINE_LEVELS in the same direction (a
#        1 px light or dark line).
#   V2a — Brand shadow end (brand right + shadow width) and, when the layout sets
#        effects.regions.clock.shadow, clock shadow end (clock x - shadow width), on each
#        band's average: brightness at the end point is within REACH_LEVELS of the plain
#        background just beyond it. With no clock shadow key the clock casts none: the
#        column next to the clock is judged the same way (no dark band; the clock fade thins
#        only the text, and these strips have none).
#   V2b — Crease at those end points: the second difference across the end point, with a
#        CREASE_STEP px step, is at most CREASE_FRACTION of the kink a straight ramp of the
#        same depth would leave. The top and bottom rows are too dark (the strip's overlay
#        and gradient go almost to black there) for 8-bit rounding to tell a straight ramp
#        from an eased one, so this uses every row where the effect is cleanly visible: the
#        plain run beside it is flat, the ramp runs one way (no text crossing it) and it is
#        at least MIN_DEPTH_LEVELS deep. No such row: reported, not judged.
#
# Ticker With Alerts Fixture has the brand hidden, so only its seams and the clock count.
# The fixture content has no items for the "alerts" / "headlines" roles, so both strips
# show background only. A clock shadow is a real shadow (it darkens the background too), so
# its far end is judged on the background like the brand's.
#
# PNGs and traces go to tests\_runs\fade_no_edge\ for review. Never clicks, never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "fade_no_edge"
$runDir  = Join-Path $PSScriptRoot "_runs\$scenarioName"
$results = @()

$layouts = @("Ticker Brand Clock Fixture", "Ticker With Alerts Fixture")

# Rows: skip the outermost row at each edge (it can carry the strip's own border), then
# use BAND_ROWS rows. Text is centered in a 48 px strip and never reaches these rows.
$EDGE_SKIP = 1
$BAND_ROWS = 4

$FRAMES       = 3
# WM_COMMAND ids of the tool row's Grid and Gaps toggles (main.cpp, Editor_DispatchMenuCmd).
$WM_COMMAND      = 0x0111
$CMD_TOGGLE_GRID = 10
$CMD_TOGGLE_GAPS = 11
$FRAME_GAP_MS = 300

# V1: a seam is checked SEAM_REACH px either side, so a line one or two pixels off the
# traced edge is still caught. LINE_LEVELS is the largest step either side of a single
# column that is still rounding, not a drawn line.
$SEAM_REACH  = 3
$LINE_LEVELS = 2

# V2a: the effect must land on the plain background to within one level (8-bit rounding).
$REACH_LEVELS = 1
# The plain background is measured over PLAIN_RUN px starting PLAIN_GAP px beyond the end
# point, away from the effect itself.
$PLAIN_GAP = 8
$PLAIN_RUN = 16

# V2b. A straight ramp of depth D over W px ends with a kink: its slope drops from D / W to
# 0 at the end point, which the eye sees as a crease. With a step of k px the second
# difference there is the slope over the last k px inside minus the slope over k px
# outside. Sampled at pixel centers with k = 3 and W = 12, a straight ramp gives about 0.83
# of D / W; curves that end at alpha 0 with zero slope give far less (smoothstep and a
# half cosine about 0.44, a quadratic about 0.17). Allowing 0.65 of the kink sits between
# them with room for rounding on rows 15 to 25 levels bright.
$CREASE_STEP     = 3
$CREASE_FRACTION = 0.65
# A row must show the effect at least this deep to take part: shallower than this, a
# level of rounding is a large part of the slope being measured.
$MIN_DEPTH_LEVELS = 12
# A row's plain run counts as flat, and its ramp as one-way, within this many levels.
$FLAT_LEVELS = 1

# Widths used when the layout file names none (the shipped layouts' values).
$DEFAULT_SHADOW_WIDTH = 12
$DEFAULT_CLOCK_SHADOW_WIDTH = 14   # RegionShadow width when the key gives none

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

# The fixture layout whose "name" matches, parsed.
function Read-LayoutJson([string]$name) {
    $dir = Join-Path $PSScriptRoot "fixtures\data\profiles"
    foreach ($f in Get-ChildItem -Path $dir -Filter "*.json" -File) {
        $j = Get-Content -Path $f.FullName -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($j.name -eq $name) { return $j }
    }
    throw "Read-LayoutJson: no fixture layout named '$name'"
}

# Same precedence as the renderer (ResolveBrandShadow): the effects region's shadow, then
# chrome.brand.drop_shadow, then brand_chrome, then the default. The clock (ResolveClockShadow)
# casts a shadow only when effects.regions.clock.shadow is set and on; 0 otherwise.
function Get-ShadowWidth($j) {
    if ($j.effects.regions.brand.shadow.width -gt 0) { return [double]$j.effects.regions.brand.shadow.width }
    if ($j.chrome.brand.drop_shadow.width -gt 0)    { return [double]$j.chrome.brand.drop_shadow.width }
    if ($j.brand_chrome.shadow_width -gt 0)          { return [double]$j.brand_chrome.shadow_width }
    return [double]$DEFAULT_SHADOW_WIDTH
}
function Get-ClockShadowWidth($j) {
    $s = $j.effects.regions.clock.shadow
    if ($null -eq $s -or $s.enabled -eq $false) { return 0.0 }
    if ($s.width -gt 0) { return [double]$s.width }
    return [double]$DEFAULT_CLOCK_SHADOW_WIDTH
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

# Column-wise mean of several rows.
function Get-RowMean($img, [int[]]$rows) {
    $prof = New-Object double[] $img.W
    for ($x = 0; $x -lt $img.W; ++$x) {
        $s = 0.0
        foreach ($ry in $rows) { $s += $img.Rows[$ry][$x] }
        $prof[$x] = $s / $rows.Count
    }
    return ,$prof
}

# Where an effect sits on a row, strip-relative. $plainDir is +1 when the plain background
# lies to the right of the end point (brand shadow), -1 when to the left (clock shadow);
# $peakX is the column where the effect is strongest (next to the widget). Returns
# @{ Ok; Why; Lo; Hi } with Lo..Hi the plain run.
function Get-EffectSpan([int]$w, [int]$endX, [int]$plainDir, [int]$peakX) {
    $p0 = $endX + $plainDir * $PLAIN_GAP
    $p1 = $endX + $plainDir * ($PLAIN_GAP + $PLAIN_RUN - 1)
    $lo = [Math]::Min($p0, $p1); $hi = [Math]::Max($p0, $p1)
    $ok = ($endX - $CREASE_STEP -ge 0) -and ($endX + $CREASE_STEP -le $w - 1) -and ($lo -ge 0) -and
          ($hi -le $w - 1) -and ($peakX -ge 0) -and ($peakX -le $w - 1)
    return @{ Ok = $ok; Lo = $lo; Hi = $hi
              Why = ("end x {0}, peak x {1} or plain run {2}..{3} outside the strip (w {4})" -f $endX, $peakX, $lo, $hi, $w) }
}

function Mean-Of([double[]]$v, [int]$a, [int]$b) {
    $s = 0.0
    for ($x = $a; $x -le $b; ++$x) { $s += $v[$x] }
    return $s / ($b - $a + 1)
}

# V2a on one band profile.
function Test-EffectReach([string]$label, [double[]]$prof, [int]$endX, [int]$plainDir, [int]$peakX) {
    $sp = Get-EffectSpan $prof.Length $endX $plainDir $peakX
    if (-not $sp.Ok) { return (Report $false ("{0}: {1}" -f $label, $sp.Why)) }
    $plain = Mean-Of $prof $sp.Lo $sp.Hi
    $reach = [Math]::Abs($prof[$endX] - $plain)
    return (Report ($reach -le $REACH_LEVELS) `
        ("{0}: at x {1} {2:N2} vs plain {3:N2} (|d| {4:N2} <= {5})" -f $label, $endX, $prof[$endX], $plain, $reach, $REACH_LEVELS))
}

# V2b on the mean of every row where the effect is cleanly visible. Returns a bool, or
# nothing when no row qualifies.
function Test-EffectCrease([string]$label, $img, [int[]]$rows, [int]$endX, [int]$plainDir, [int]$peakX, [double]$width) {
    $sp = Get-EffectSpan $img.W $endX $plainDir $peakX
    if (-not $sp.Ok) { return (Report $false ("{0}: {1}" -f $label, $sp.Why)) }
    $use = @()
    foreach ($ry in $rows) {
        $v = $img.Rows[$ry]
        $run = $v[$sp.Lo..$sp.Hi] | Measure-Object -Minimum -Maximum
        if ($run.Maximum - $run.Minimum -gt $FLAT_LEVELS) { continue }
        $plain = Mean-Of $v $sp.Lo $sp.Hi
        $depth = $plain - $v[$peakX]
        if ([Math]::Abs($depth) -lt $MIN_DEPTH_LEVELS) { continue }
        # One-way: walking from the peak to the plain side, brightness never steps back
        # (against the direction of depth) by more than FLAT_LEVELS.
        $sign = [Math]::Sign($depth); $oneWay = $true
        $limitX = $endX + $plainDir * $CREASE_STEP
        for ($x = $peakX; $x -ne $limitX; $x += $plainDir) {
            if ($sign * ($v[$x + $plainDir] - $v[$x]) -lt -$FLAT_LEVELS) { $oneWay = $false; break }
        }
        if ($oneWay) { $use += $ry }
    }
    if ($use.Count -eq 0) {
        Write-Host ("  info  {0}: no row shows it {1}+ levels deep and clean; crease not judged" -f $label, $MIN_DEPTH_LEVELS)
        return
    }
    $prof  = Get-RowMean $img $use
    $plain = Mean-Of $prof $sp.Lo $sp.Hi
    $depth = [Math]::Abs($plain - $prof[$peakX])
    $k = $CREASE_STEP
    $inside  = [Math]::Abs($prof[$endX] - $prof[$endX - $plainDir * $k]) / $k
    $outside = [Math]::Abs($prof[$endX + $plainDir * $k] - $prof[$endX]) / $k
    $d2 = [Math]::Abs($inside - $outside)
    $kink = $depth / $width
    $limit = $CREASE_FRACTION * $kink
    return (Report ($d2 -le $limit) `
        ("{0}: 2nd diff {1:N3}/px <= {2:N3} ({3} of a straight ramp's {4:N3}; depth {5:N1} over {6} px; {7} rows)" -f `
         $label, $d2, $limit, $CREASE_FRACTION, $kink, $depth, $width, $use.Count))
}

# Seams on one strip-relative row: interior edges of the leaf zones covering it, the brand's
# right edge and the clock's left edge.
function Get-Seams([int]$ry, $strip, $leaves, $layout) {
    $absY = $strip.Y + $ry
    $s = @()
    foreach ($z in $leaves) {
        if ($absY -lt $z.Y -or $absY -ge $z.Y + $z.H) { continue }
        $s += ($z.X - $strip.X); $s += ($z.X + $z.W - $strip.X)
    }
    $b = $layout.Brand; $c = $layout.Clock
    if ($b -and $absY -ge $b.Y -and $absY -lt $b.Y + $b.H) { $s += ($b.X + $b.W - $strip.X) }
    if ($c -and $absY -ge $c.Y -and $absY -lt $c.Y + $c.H) { $s += ($c.X - $strip.X) }
    return @($s | Where-Object { $_ -gt 0 -and $_ -lt $strip.W } | Sort-Object -Unique)
}

foreach ($name in $layouts) {
    $slug = ($name -replace '[^A-Za-z0-9]+', '_').Trim('_')
    $tracePath = Join-Path $runDir "$slug.log"
    Write-Host "-- $name"
    $json = Read-LayoutJson $name
    $shadowW = Get-ShadowWidth $json
    $fadeW   = Get-ClockShadowWidth $json

    $ctx = Boot-Editor -ProfileName $name -TracePath $tracePath -WindowW 1920 -WindowH 600 -NoOverlay
    try {
        $layout = $null
        for ($t = 0; $t -lt 60; ++$t) {
            Start-Sleep -Milliseconds 50   # poll interval
            $layout = Get-StripLayout -TracePath $tracePath
            if ($layout -and $layout.Zones.Count -gt 0 -and $null -ne $layout.Zoom) { break }
        }
        if ($null -eq $layout -or $layout.Zones.Count -eq 0) {
            $results += Report $false "${name}: no zone-rect lines in the trace"
            continue
        }

        # V0
        $results += Report (($null -ne $layout.Zoom) -and [Math]::Abs($layout.Zoom - 1.0) -lt 0.0005 -and $layout.Overlay -eq 0) `
            ("{0} V0: zoom {1}, overlay {2}" -f $name, $layout.Zoom, $layout.Overlay)

        # The strip: everything the leaf zones, brand and clock cover.
        $leaves = @($layout.Zones | Where-Object { $_.Leaf })
        $parts  = @($leaves) + @(@($layout.Brand, $layout.Clock) | Where-Object { $null -ne $_ })
        $sx0 = ($parts | ForEach-Object { $_.X } | Measure-Object -Minimum).Minimum
        $sy0 = ($parts | ForEach-Object { $_.Y } | Measure-Object -Minimum).Minimum
        $sx1 = ($parts | ForEach-Object { $_.X + $_.W } | Measure-Object -Maximum).Maximum
        $sy1 = ($parts | ForEach-Object { $_.Y + $_.H } | Measure-Object -Maximum).Maximum
        $strip = @{ X = [int]$sx0; Y = [int]$sy0; W = [int]($sx1 - $sx0); H = [int]($sy1 - $sy0) }
        Write-Host ("  info  strip {0},{1} {2}x{3}; brand shadow {4} px, clock shadow {5} px" -f $strip.X, $strip.Y, $strip.W, $strip.H, $shadowW, $fadeW)

        $topRows    = @($EDGE_SKIP..($EDGE_SKIP + $BAND_ROWS - 1))
        $bottomRows = @(($strip.H - $EDGE_SKIP - $BAND_ROWS)..($strip.H - $EDGE_SKIP - 1))
        $bands      = @(@{ Name = "top"; Rows = $topRows }, @{ Name = "bottom"; Rows = $bottomRows })
        $innerRows  = @($EDGE_SKIP..($strip.H - $EDGE_SKIP - 1))

        $effects = @()
        if ($layout.Brand) {
            $bRight = $layout.Brand.X + $layout.Brand.W - $strip.X
            $effects += @{ Label = "brand shadow end"; EndX = [int][Math]::Round($bRight + $shadowW)
                           Dir = 1; PeakX = $bRight; Width = $shadowW }
        }
        if ($layout.Clock) {
            $cLeft = $layout.Clock.X - $strip.X
            if ($fadeW -gt 0) {
                $effects += @{ Label = "clock shadow end"; EndX = [int][Math]::Round($cLeft - $fadeW)
                               Dir = -1; PeakX = $cLeft - 1; Width = $fadeW }
            } else {
                $effects += @{ Label = "no clock shadow"; EndX = $cLeft - 1
                               Dir = -1; PeakX = $cLeft - 1; Width = 0; NoCrease = $true }
            }
        }

        # Keep the real cursor's hover off the strip: a posted move to a point below it.
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]0,
                               (MakeLParam ($strip.X + 8) ($strip.Y + $strip.H + 160))) | Out-Null
        # The editor's Grid and Gaps guides are drawn over the seams and both start on in
        # Design; turn them off (the tool row's commands) so only the strip is measured.
        foreach ($cmd in @($CMD_TOGGLE_GRID, $CMD_TOGGLE_GAPS)) {
            [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
        }
        Sync-Editor -Hwnd $ctx.Hwnd

        for ($f = 1; $f -le $FRAMES; ++$f) {
            $png = Join-Path $runDir "$slug.$f.png"
            Capture-Rect -Hwnd $ctx.Hwnd -Rect $strip -OutPath $png
            $img = Read-Rows $png
            $tag = "{0} f{1}" -f $name, $f

            # V1
            $seamsSeen = @{}
            $bad = @{}
            foreach ($ry in ($topRows + $bottomRows)) {
                $v = $img.Rows[$ry]
                foreach ($sx in (Get-Seams $ry $strip $leaves $layout)) {
                    $seamsSeen[$sx] = $true
                    for ($c = [Math]::Max(1, $sx - $SEAM_REACH); $c -le [Math]::Min($img.W - 2, $sx + $SEAM_REACH); ++$c) {
                        $a = $v[$c] - $v[$c - 1]; $b = $v[$c] - $v[$c + 1]
                        if (($a -gt $LINE_LEVELS -and $b -gt $LINE_LEVELS) -or ($a -lt -$LINE_LEVELS -and $b -lt -$LINE_LEVELS)) {
                            if (-not $bad.ContainsKey($sx)) {
                                $bad[$sx] = "row {0} col {1}: {2:N1} between {3:N1} and {4:N1}" -f $ry, $c, $v[$c], $v[$c - 1], $v[$c + 1]
                            }
                        }
                    }
                }
            }
            foreach ($sx in ($seamsSeen.Keys | Sort-Object)) {
                $ok = -not $bad.ContainsKey($sx)
                $results += Report $ok ("{0} V1: seam at x {1}: {2}" -f $tag, $sx, $(if ($ok) { "no 1 px line" } else { $bad[$sx] }))
            }

            foreach ($e in $effects) {
                # V2a
                foreach ($band in $bands) {
                    $prof = Get-RowMean $img $band.Rows
                    $results += Test-EffectReach ("{0} V2a {1} ({2})" -f $tag, $e.Label, $band.Name) $prof $e.EndX $e.Dir $e.PeakX
                }
                # V2b
                if ($e.NoCrease) { continue }
                $r = Test-EffectCrease ("{0} V2b {1}" -f $tag, $e.Label) $img $innerRows $e.EndX $e.Dir $e.PeakX $e.Width
                if ($null -ne $r) { $results += $r }
            }
            if ($f -lt $FRAMES) { Start-Sleep -Milliseconds $FRAME_GAP_MS }   # capture window
        }
    }
    finally { Stop-Editor -Ctx $ctx }
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
