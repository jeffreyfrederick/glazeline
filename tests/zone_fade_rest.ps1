# ──────────────────────────────────────────────────────────────────────
# A zone's own Fade keeps resting text out of its faded band, as the clock's fade does.
#
# Works on a temporary copy of assets (in tests/_runs) with three layouts added, each the
# shipped Ticker (1280 x 48, brand 168 left, clock 140 right, one "headlines" zone) with the
# headlines' scroll_delay raised to HOLD_S so the start frame holds still for the whole run.
#   "Rest Fade Both"  effects.regions.headlines.fade {side both, width 96}; the clock fade as
#                     shipped (96), so the zone's right band and the clock's overlap.
#   "Rest Fade Left"  headlines fade {side left, width 96}; clock fade off.
#   "Rest No Fade"    no headlines fade; clock fade off.
# The zone-rest trace gives where content comes to rest, in canvas pixels.
#   R1 — Fade Both: rest left = band left + 96 and rest right = band right - 96 (each edge
#        keeps the larger reservation: the zone fade beats the 12 px brand gap on the left,
#        and the zone and clock bands overlap on the right, not added).
#   "Rest Right Both" the Both layout, zone aligned right, a still word "REST" (role short).
#   "Rest Fit Both"   the Both layout, a ticker line (role fit) wider than the 780 px between
#                     the bands but narrower than the 960 px the gap alone leaves; no delay.
#   "Rest Fit None"   the same line in the No Fade layout.
#   R2 — Fade Both: at the start frame no column of the left 96 px band is brighter than the
#        same row of the zone's darkest column (the background) by more than TEXT_DELTA:
#        the line starts past the band. The start frame is checked to hold still. (The
#        shipped line is wider than the zone, so its tail runs on into the right band and
#        fades out there, as at the clock; R5 checks text resting at the right end.)
#   R3 — Fade Left: rest left = band left + 96; rest right is No Fade's rest right (the
#        right side reserves nothing). No Fade: rest left = band left + 12 (the gap only).
#   R4 — Fade Left: the left band holds no resting text (as R2).
#   R5 — Right Both: the right band holds no text; the word ends just before it.
#   R6 — Fit: the line holds still in Fit None and scrolls in Fit Both.
# PNGs and traces go to tests\_runs\zone_fade_rest\. Never clicks, never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "zone_fade_rest"
$runDir  = Join-Path $PSScriptRoot "_runs\$scenarioName"
$results = @()

$STRIP_W     = 1280
$FADE_W      = 96
$BRAND_GAP   = 12      # the brand's default margin_right
$HOLD_S      = 60      # scroll_delay: the start frame holds this long
$TEXT_DELTA  = 24      # brightness over the background that counts as text (0..255)
$STILL_GAP_MS = 400   # time: the two frame grabs this far apart
$FIT_TEXT    = "THE QUICK BROWN FOX JUMPS OVER THE LAZY DOG AND RUNS AWAY FAST"
$FIT_MARGIN  = 16      # R6: the line's ink must clear both widths by this much to count
$WM_COMMAND      = 0x0111
$CMD_TOGGLE_GRID = 10
$CMD_TOGGLE_GAPS = 11
$LAYOUT_WAIT_TRIES   = 60
$LAYOUT_WAIT_STEP_MS = 50    # poll interval

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "..\assets") $tmp -Recurse
New-Item -ItemType Directory -Path $runDir -Force | Out-Null

# Extra content, matched by role: a short still word, and a ticker line about FIT_TARGET px
# wide (fits the 960 px the gap leaves, not the 780 px between the fade bands).
Add-Content (Join-Path $tmp "content.gzl") @"

<zone id="short"><group><slide mode="static"><text>REST</text></slide></group></zone>
<zone id="fit"><group><slide mode="ticker"><text>$FIT_TEXT</text></slide></group></zone>
"@

# $role: the zone's role (its id stays "headlines", so the headlines effects, fade included,
# reach it through the id). $delay: the role's scroll_delay.
function Write-Layout([string]$file, [string]$name, $zoneFade, [bool]$clockFadeOn,
                      [string]$role = "headlines", [string]$align = "", [double]$delay = $HOLD_S) {
    $j = Get-Content (Join-Path $tmp "profiles\ticker.json") -Raw | ConvertFrom-Json
    $j.name = $name
    $j.zones[0].role = $role
    if ($align) { $j.zones[0] | Add-Member -NotePropertyName align -NotePropertyValue $align -Force }
    $regions = $j.effects.regions
    if ($zoneFade) { $regions.headlines | Add-Member -NotePropertyName fade -NotePropertyValue $zoneFade -Force }
    if (-not $clockFadeOn) { $regions.clock.fade.enabled = $false }
    $j.animation_overrides = [pscustomobject]@{ $role = [pscustomobject]@{ scroll_delay = $delay } }
    $j | ConvertTo-Json -Depth 20 | Set-Content (Join-Path $tmp "profiles\$file") -Encoding UTF8
}
$both = [pscustomobject]@{ enabled = $true; side = "both"; width = $FADE_W }
Write-Layout "rest-fade-both.json"  "Rest Fade Both"  $both $true
Write-Layout "rest-fade-left.json"  "Rest Fade Left"  ([pscustomobject]@{ enabled = $true; side = "left"; width = $FADE_W }) $false
Write-Layout "rest-no-fade.json"    "Rest No Fade"    $null $false
Write-Layout "rest-right-both.json" "Rest Right Both" $both $true "short" "right"
Write-Layout "rest-fit-both.json"   "Rest Fit Both"   $both $true "fit" "" 0
Write-Layout "rest-fit-none.json"   "Rest Fit None"   $null $false "fit" "" 0

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

# Brightness (mean of R, G, B) of every pixel: @{ W; H; V = double[y][x] }.
function Read-Image([string]$path) {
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
        $rows = @()
        for ($y = 0; $y -lt $bmp.Height; ++$y) {
            $v = New-Object double[] $bmp.Width
            $o = $y * $stride
            for ($x = 0; $x -lt $bmp.Width; ++$x) {
                $p = $o + 4 * $x
                $v[$x] = ($bytes[$p] + $bytes[$p + 1] + $bytes[$p + 2]) / 3.0
            }
            $rows += ,$v
        }
        return @{ W = $bmp.Width; H = $bmp.Height; V = $rows }
    } finally { $bmp.Dispose() }
}

# Boots a layout; returns @{ Rest; Img; Still; Zone } (Zone strip-relative).
function Measure-Layout([string]$name) {
    $slug = ($name -replace '[^A-Za-z0-9]+', '_').Trim('_')
    $tracePath = Join-Path $runDir "$slug.log"
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$name`"}" -NoNewline
    $ctx = Boot-Editor -ProfileName $name -TracePath $tracePath -WindowW 1920 -WindowH 600 -NoOverlay
    $out = @{ Rest = $null; Img = $null; Still = $false; Zone = $null }
    try {
        $layout = $null
        for ($t = 0; $t -lt $LAYOUT_WAIT_TRIES; ++$t) {
            Start-Sleep -Milliseconds $LAYOUT_WAIT_STEP_MS
            $layout = Get-StripLayout -TracePath $tracePath
            if ($layout -and @($layout.Zones | Where-Object { $_.Leaf -and $_.Drawn }).Count -gt 0) { break }
        }
        $root = $(if ($layout) { $layout.Zones | Where-Object { $_.Idx -eq 0 } | Select-Object -First 1 })
        $zone = $(if ($layout) { $layout.Zones | Where-Object { $_.Zone -eq "headlines" -and $_.Leaf } | Select-Object -First 1 })
        if ($null -eq $root -or $null -eq $zone) { return $out }
        $out.Zone = @{ L = $zone.X - $root.X; R = $zone.X - $root.X + $zone.W }
        $rest = Select-String -Path $tracePath -Pattern 'zone-rest zone="headlines" left=(-?\d+) right=(-?\d+) band_left=(-?\d+) band_right=(-?\d+)' |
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
        $rect = @{ X = $root.X; Y = $root.Y; W = $root.W; H = $root.H }
        $png1 = Join-Path $runDir "$slug.1.png"; $png2 = Join-Path $runDir "$slug.2.png"
        Capture-Rect -Hwnd $ctx.Hwnd -Rect $rect -OutPath $png1 | Out-Null
        Start-Sleep -Milliseconds $STILL_GAP_MS   # capture window
        Capture-Rect -Hwnd $ctx.Hwnd -Rect $rect -OutPath $png2 | Out-Null
        $a = Read-Image $png1; $b = Read-Image $png2
        $same = ($a.W -eq $b.W) -and ($a.H -eq $b.H)
        # The clock's digits may tick; compare the zone's columns only.
        for ($y = 0; $same -and $y -lt $a.H; ++$y) {
            for ($x = $out.Zone.L; $x -lt $out.Zone.R; ++$x) { if ($a.V[$y][$x] -ne $b.V[$y][$x]) { $same = $false; break } }
        }
        $out.Img = $a; $out.Still = $same
    }
    finally { Stop-Editor -Ctx $ctx }
    return $out
}

# Columns [x0, x1) holding text: brighter than the background (the zone's darkest column,
# row by row) by more than TEXT_DELTA. Returns the first such column, or -1.
function Find-Text($img, [int]$zoneL, [int]$zoneR, [int]$x0, [int]$x1, [switch]$Last) {
    $bg = New-Object double[] $img.H
    $best = [double]::MaxValue; $bestX = $zoneL
    for ($x = $zoneL + $FADE_W; $x -lt $zoneR - $FADE_W; ++$x) {
        $s = 0.0; for ($y = 0; $y -lt $img.H; ++$y) { $s += $img.V[$y][$x] }
        if ($s -lt $best) { $best = $s; $bestX = $x }
    }
    for ($y = 0; $y -lt $img.H; ++$y) { $bg[$y] = $img.V[$y][$bestX] }
    $found = -1
    for ($x = $x0; $x -lt $x1; ++$x) {
        for ($y = 0; $y -lt $img.H; ++$y) {
            if ($img.V[$y][$x] - $bg[$y] -gt $TEXT_DELTA) { $found = $x; break }
        }
        if ($found -ge 0 -and -not $Last) { return $found }
    }
    return $found
}

function Fmt-Rest($r) {
    if ($null -eq $r) { return "(none)" }
    return ("left {0} right {1} band {2}..{3}" -f $r.Left, $r.Right, $r.BandL, $r.BandR)
}

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp
try {
    Write-Host "-- Rest Fade Both"
    $both = Measure-Layout "Rest Fade Both"
    $r = $both.Rest
    $results += Report (($null -ne $r) -and $r.Left -eq $r.BandL + $FADE_W -and $r.Right -eq $r.BandR - $FADE_W) `
        ("R1 Fade Both: rest {0} (want left = band left + {1}, right = band right - {1})" -f (Fmt-Rest $r), $FADE_W)
    if ($both.Img) {
        $results += Report $both.Still "R2 Fade Both: the start frame holds still"
        $hitL = Find-Text $both.Img $both.Zone.L $both.Zone.R $both.Zone.L ($both.Zone.L + $FADE_W)
        $results += Report ($hitL -lt 0) ("R2 Fade Both: no resting text in the left band x {0}..{1} (first text column {2})" -f `
            $both.Zone.L, ($both.Zone.L + $FADE_W - 1), $hitL)
        $mid = Find-Text $both.Img $both.Zone.L $both.Zone.R ($both.Zone.L + $FADE_W) ($both.Zone.R - $FADE_W)
        $results += Report ($mid -ge 0) ("R2 Fade Both: text shows between the bands (first text column {0})" -f $mid)
    } else { $results += Report $false "R2 Fade Both: no strip in the trace" }

    Write-Host "-- Rest Fade Left / Rest No Fade"
    $left = Measure-Layout "Rest Fade Left"
    $none = Measure-Layout "Rest No Fade"
    $results += Report (($null -ne $none.Rest) -and $none.Rest.Left -eq $none.Rest.BandL + $BRAND_GAP) `
        ("R3 No Fade: rest {0} (want left = band left + {1})" -f (Fmt-Rest $none.Rest), $BRAND_GAP)
    $results += Report (($null -ne $left.Rest) -and ($null -ne $none.Rest) -and
                        $left.Rest.Left -eq $left.Rest.BandL + $FADE_W -and $left.Rest.Right -eq $none.Rest.Right) `
        ("R3 Fade Left: rest {0} (want left = band left + {1}, right = No Fade's {2})" -f (Fmt-Rest $left.Rest), $FADE_W, $none.Rest.Right)
    if ($left.Img) {
        $results += Report $left.Still "R4 Fade Left: the start frame holds still"
        $hitL = Find-Text $left.Img $left.Zone.L $left.Zone.R $left.Zone.L ($left.Zone.L + $FADE_W)
        $results += Report ($hitL -lt 0) ("R4 Fade Left: no resting text in the left band x {0}..{1} (first text column {2})" -f `
            $left.Zone.L, ($left.Zone.L + $FADE_W - 1), $hitL)
    } else { $results += Report $false "R4 Fade Left: no strip in the trace" }

    Write-Host "-- Rest Right Both"
    $right = Measure-Layout "Rest Right Both"
    if ($right.Img) {
        $results += Report $right.Still "R5 Right Both: the still word holds still"
        $hitR = Find-Text $right.Img $right.Zone.L $right.Zone.R ($right.Zone.R - $FADE_W) $right.Zone.R
        $results += Report ($hitR -lt 0) ("R5 Right Both: no resting text in the right band x {0}..{1} (first text column {2})" -f `
            ($right.Zone.R - $FADE_W), ($right.Zone.R - 1), $hitR)
        $end = Find-Text $right.Img $right.Zone.L $right.Zone.R $right.Zone.L $right.Zone.R -Last
        $results += Report (($end -ge 0) -and ($end -lt $right.Zone.R - $FADE_W) -and ($end -ge $right.Zone.R - $FADE_W - $FIT_MARGIN)) `
            ("R5 Right Both: the word ends just before the right band (last text column {0}, band from {1})" -f $end, ($right.Zone.R - $FADE_W))
    } else { $results += Report $false "R5 Right Both: no strip in the trace" }

    Write-Host "-- Rest Fit None / Rest Fit Both"
    $fitNone = Measure-Layout "Rest Fit None"
    $fitBoth = Measure-Layout "Rest Fit Both"
    if ($fitNone.Img -and $fitBoth.Img -and $fitNone.Rest -and $fitBoth.Rest) {
        $first = Find-Text $fitNone.Img $fitNone.Zone.L $fitNone.Zone.R $fitNone.Zone.L $fitNone.Zone.R
        $last  = Find-Text $fitNone.Img $fitNone.Zone.L $fitNone.Zone.R $fitNone.Zone.L $fitNone.Zone.R -Last
        $ink   = $last - $first + 1
        $clearW = $fitBoth.Rest.Right - $fitBoth.Rest.Left
        $noneW  = $fitNone.Rest.Right - $fitNone.Rest.Left
        $results += Report (($ink -gt $clearW + $FIT_MARGIN) -and ($ink -lt $noneW - $FIT_MARGIN)) `
            ("R6 setup: the line ({0} px of ink) is wider than the clear {1} px and narrower than {2} px" -f $ink, $clearW, $noneW)
        $results += Report $fitNone.Still "R6 Fit None: the line fits and holds still"
        $results += Report (-not $fitBoth.Still) "R6 Fit Both: the line no longer fits between the bands and scrolls"
    } else { $results += Report $false "R6: no strip in the trace" }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
