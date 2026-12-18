# ──────────────────────────────────────────────────────────────────────
# Zone positions have one truth: what the layout compiles is what is drawn, and the brand
# and clock reserve their own width at the strip ends.
#
# Boots each layout at 100% (no fit) with Overlay off, then reads the newest layout from
# the zone-rect / zone-drawn / chrome-rect / strip-size test traces:
#   V0 — The canvas is at 100% (zoom=1.000), so trace pixels are canvas pixels.
#   V1 — Every leaf zone has a zone-drawn line, and it equals its zone-rect exactly
#        (x, y, w, h, whole pixels, no tolerance).
#   V2 — No leaf zone overlaps the brand or the clock horizontally on rows they share.
# Per layout:
#   Ticker With Alerts Fixture (brand hidden, clock 140, alerts fixed 240, headlines fill):
#     V3 — alerts w == 240; headlines x == alerts x + 240; headlines right edge == clock x.
#   Ticker Brand Clock Fixture (brand 168, clock 140, headlines fill):
#     V3 — brand w == 168, clock w == 140; headlines x == brand right edge; headlines
#          right edge == clock x.
#   Profile 1 (two rows) and Sidebar + Ticker (two fixed / fill columns with a gap):
#     V1 and V2 only.
#   Nested Overflow Fixture (a 400 px row holding two 300 px zones):
#     V4 — no_c, which sticks out of its row, shows only up to the row's right edge; the
#          zones that fit show whole; no_d after the row is not covered.
#
# Never clicks, never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "widget_positions"
$results = @()

# Layouts that show the brand and clock with zones beside them, and two older fixtures with
# several zones (names as in each file's "name").
$layouts = @(
    "Ticker With Alerts Fixture",
    "Ticker Brand Clock Fixture",
    "Profile 1",
    "Sidebar + Ticker",
    "Nested Overflow Fixture"
)

# Exact sizes from the fixture files (ticker-with-alerts.json, ticker-brand-clock.json).
$ALERTS_ROW_WIDTH = 240
$BRAND_WIDTH      = 168
$CLOCK_WIDTH      = 140

# How long to wait for the first layout with zone-drawn lines after boot.
$LAYOUT_WAIT_TRIES   = 150
$LAYOUT_WAIT_STEP_MS = 20    # poll interval (same 3 s in all)

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Fmt-Rect($r) {
    if ($null -eq $r) { return "(none)" }
    return ("{0},{1} {2}x{3}" -f $r.X, $r.Y, $r.W, $r.H)
}
function Find-Zone($layout, [string]$id) {
    return $layout.Zones | Where-Object { $_.Zone -eq $id -and $_.Leaf } | Select-Object -First 1
}

foreach ($name in $layouts) {
    $slug = ($name -replace '[^A-Za-z0-9]+', '_').Trim('_')
    $tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.$slug.log"
    Write-Host "-- $name"
    $ctx = Boot-Editor -ProfileName $name -TracePath $tracePath -WindowW 1920 -WindowH 900 -NoOverlay
    try {
        $layout = $null
        for ($t = 0; $t -lt $LAYOUT_WAIT_TRIES; ++$t) {
            Start-Sleep -Milliseconds $LAYOUT_WAIT_STEP_MS   # poll interval
            $layout = Get-StripLayout -TracePath $tracePath
            if ($layout -and @($layout.Zones | Where-Object { $_.Leaf -and $_.Drawn }).Count -gt 0) { break }
        }
        if ($null -eq $layout -or $layout.Zones.Count -eq 0) {
            $results += Report $false "${name}: no zone-rect lines in the trace"
            continue
        }

        # V0
        $results += Report (($null -ne $layout.Zoom) -and [Math]::Abs($layout.Zoom - 1.0) -lt 0.0005) `
            ("{0} V0: zoom {1}" -f $name, $layout.Zoom)

        # V1
        $leaves = @($layout.Zones | Where-Object { $_.Leaf })
        foreach ($z in $leaves) {
            $d = $z.Drawn
            $same = ($null -ne $d) -and $d.Zone -eq $z.Zone -and $d.X -eq $z.X -and $d.Y -eq $z.Y -and
                    $d.W -eq $z.W -and $d.H -eq $z.H
            $results += Report $same ("{0} V1: '{1}' compiled {2}, drawn {3}" -f $name, $z.Zone, (Fmt-Rect $z), (Fmt-Rect $d))
        }

        # V2
        foreach ($which in @("Brand", "Clock")) {
            $c = $layout[$which]
            if ($null -eq $c) { Write-Host ("  info  {0}: {1} hidden" -f $name, $which.ToLower()); continue }
            foreach ($z in $leaves) {
                $shareRows = ($z.Y -lt $c.Y + $c.H) -and ($c.Y -lt $z.Y + $z.H)
                $overlapX  = ($z.X -lt $c.X + $c.W) -and ($c.X -lt $z.X + $z.W)
                $results += Report (-not ($shareRows -and $overlapX)) `
                    ("{0} V2: '{1}' {2} clear of the {3} {4}" -f $name, $z.Zone, (Fmt-Rect $z), $which.ToLower(), (Fmt-Rect $c))
            }
        }

        # V3
        if ($name -eq "Ticker With Alerts Fixture") {
            $a = Find-Zone $layout "alerts"; $h = Find-Zone $layout "headlines"; $c = $layout.Clock
            if ($null -eq $a -or $null -eq $h -or $null -eq $c) {
                $results += Report $false ("{0} V3: alerts {1}, headlines {2}, clock {3}" -f $name, (Fmt-Rect $a), (Fmt-Rect $h), (Fmt-Rect $c))
            } else {
                $results += Report ($a.W -eq $ALERTS_ROW_WIDTH) ("{0} V3: alerts w {1} (want {2})" -f $name, $a.W, $ALERTS_ROW_WIDTH)
                $results += Report ($h.X -eq $a.X + $ALERTS_ROW_WIDTH) `
                    ("{0} V3: headlines x {1} (want alerts x {2} + {3})" -f $name, $h.X, $a.X, $ALERTS_ROW_WIDTH)
                $results += Report ($h.X + $h.W -eq $c.X) `
                    ("{0} V3: headlines right {1} (want clock x {2})" -f $name, ($h.X + $h.W), $c.X)
            }
        }
        if ($name -eq "Ticker Brand Clock Fixture") {
            $h = Find-Zone $layout "headlines"; $b = $layout.Brand; $c = $layout.Clock
            if ($null -eq $h -or $null -eq $b -or $null -eq $c) {
                $results += Report $false ("{0} V3: brand {1}, headlines {2}, clock {3}" -f $name, (Fmt-Rect $b), (Fmt-Rect $h), (Fmt-Rect $c))
            } else {
                $results += Report (($b.W -eq $BRAND_WIDTH) -and ($c.W -eq $CLOCK_WIDTH)) `
                    ("{0} V3: brand w {1} (want {2}), clock w {3} (want {4})" -f $name, $b.W, $BRAND_WIDTH, $c.W, $CLOCK_WIDTH)
                $results += Report ($h.X -eq $b.X + $b.W) `
                    ("{0} V3: headlines x {1} (want brand right {2})" -f $name, $h.X, ($b.X + $b.W))
                $results += Report ($h.X + $h.W -eq $c.X) `
                    ("{0} V3: headlines right {1} (want clock x {2})" -f $name, ($h.X + $h.W), $c.X)
            }
        }

        # V4
        if ($name -eq "Nested Overflow Fixture") {
            $c = Find-Zone $layout "no_c"
            $row = $(if ($c) { $layout.Zones | Where-Object { $_.Idx -eq $c.Parent } | Select-Object -First 1 })
            if ($null -eq $c -or $null -eq $row -or $null -eq $c.Drawn -or $null -eq $c.Drawn.VisW) {
                $results += Report $false ("{0} V4: no_c {1}, its row {2}, visible width traced" -f $name, (Fmt-Rect $c), (Fmt-Rect $row))
            } else {
                $rowRight = $row.X + $row.W
                $results += Report (($c.Drawn.VisX -eq $c.X) -and ($c.Drawn.VisX + $c.Drawn.VisW -eq $rowRight)) `
                    ("{0} V4: no_c shows {1}..{2} (want {3}..{4}, the row's right edge)" -f $name, $c.Drawn.VisX, ($c.Drawn.VisX + $c.Drawn.VisW), $c.X, $rowRight)
                foreach ($id in @("no_a", "no_b", "no_d")) {
                    $z = Find-Zone $layout $id
                    $ok = ($null -ne $z) -and ($null -ne $z.Drawn) -and ($z.Drawn.VisX -eq $z.X) -and ($z.Drawn.VisW -eq $z.W)
                    $results += Report $ok ("{0} V4: '{1}' shows whole ({2})" -f $name, $id, (Fmt-Rect $z))
                }
            }
        }
    }
    finally { Stop-Editor -Ctx $ctx }
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
