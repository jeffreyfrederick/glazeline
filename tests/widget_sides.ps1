# ──────────────────────────────────────────────────────────────────────
# brand_chrome.side and clock_chrome.side put each widget at the end of the strip they
# name; when both share an end the brand is on the outside and the clock next to it.
#
# Works on a temporary copy of tests/fixtures/data (in tests/_runs) with three layouts
# added; the fixtures themselves are not touched. Each is 1280 x 48, brand 168, clock 140,
# one Fill zone "ws_zone".
#   "Sides Swapped"     brand right, clock left.
#   "Sides Both Left"   brand left, clock left  (brand at the strip's left edge).
#   "Sides Both Right"  brand right, clock right (brand at the strip's right edge).
# Per layout, from the chrome-rect / zone-rect / zone-drawn traces (client pixels, 100%):
#   V1 — brand and clock widths are 168 and 140, at the expected x.
#   V2 — the zone fills exactly the band between the widgets' inner edges, and is drawn
#        where it was compiled.
#   V3 — the zone is clear of both widgets.
# Never clicks, never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "widget_sides"
$results = @()

$STRIP_W     = 1280
$STRIP_H     = 48
$BRAND_WIDTH = 168
$CLOCK_WIDTH = 140
$LAYOUT_WAIT_TRIES   = 150
$LAYOUT_WAIT_STEP_MS = 20    # poll interval

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse

function Write-Layout([string]$file, [string]$name, [string]$brandSide, [string]$clockSide) {
    $json = @"
{
  "name": "$name",
  "container_width": $STRIP_W,
  "container_height": $STRIP_H,
  "brand": { "width": $BRAND_WIDTH },
  "clock": { "width": $CLOCK_WIDTH },
  "zones": [ { "role": "ws_zone", "id": "ws_zone", "layout_mode": "static" } ],
  "profile_layout": { "type": "row", "children": [ { "zone": "ws_zone", "flex": 1 } ] },
  "brand_chrome": { "side": "$brandSide", "shadow_width": 12 },
  "clock_chrome": { "side": "$clockSide", "fade_width": 96 }
}
"@
    Set-Content (Join-Path $tmp "profiles\$file") $json -NoNewline
}
Write-Layout "sides-swapped.json"    "Sides Swapped"    "right" "left"
Write-Layout "sides-both-left.json"  "Sides Both Left"  "left"  "left"
Write-Layout "sides-both-right.json" "Sides Both Right" "right" "right"

# Expected positions relative to the strip's left edge: brand x, clock x.
$cases = @(
    @{ Name = "Sides Swapped";    BrandX = $STRIP_W - $BRAND_WIDTH; ClockX = 0 }
    @{ Name = "Sides Both Left";  BrandX = 0;                       ClockX = $BRAND_WIDTH }
    @{ Name = "Sides Both Right"; BrandX = $STRIP_W - $BRAND_WIDTH; ClockX = $STRIP_W - $BRAND_WIDTH - $CLOCK_WIDTH }
)

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Fmt-Rect($r) {
    if ($null -eq $r) { return "(none)" }
    return ("{0},{1} {2}x{3}" -f $r.X, $r.Y, $r.W, $r.H)
}

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp
try {
    foreach ($c in $cases) {
        $name = $c.Name
        $slug = ($name -replace '[^A-Za-z0-9]+', '_').Trim('_')
        $tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.$slug.log"
        Write-Host "-- $name"
        Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$name`"}" -NoNewline
        $ctx = Boot-Editor -ProfileName $name -TracePath $tracePath -WindowW 1920 -WindowH 600 -NoOverlay
        try {
            $layout = $null
            for ($t = 0; $t -lt $LAYOUT_WAIT_TRIES; ++$t) {
                Start-Sleep -Milliseconds $LAYOUT_WAIT_STEP_MS
                $layout = Get-StripLayout -TracePath $tracePath
                if ($layout -and @($layout.Zones | Where-Object { $_.Leaf -and $_.Drawn }).Count -gt 0) { break }
            }
        }
        finally { Stop-Editor -Ctx $ctx }

        $root = $(if ($layout) { $layout.Zones | Where-Object { $_.Idx -eq 0 } | Select-Object -First 1 })
        $zone = $(if ($layout) { $layout.Zones | Where-Object { $_.Zone -eq "ws_zone" -and $_.Leaf } | Select-Object -First 1 })
        $b = $(if ($layout) { $layout.Brand }); $k = $(if ($layout) { $layout.Clock })
        if ($null -eq $root -or $null -eq $zone -or $null -eq $b -or $null -eq $k) {
            $results += Report $false ("{0}: strip {1}, zone {2}, brand {3}, clock {4}" -f $name, (Fmt-Rect $root), (Fmt-Rect $zone), (Fmt-Rect $b), (Fmt-Rect $k))
            continue
        }
        $sx = $root.X

        # V1
        $results += Report (($b.W -eq $BRAND_WIDTH) -and ($b.X - $sx -eq $c.BrandX)) `
            ("{0} V1: brand {1} (want x {2}, w {3})" -f $name, (Fmt-Rect $b), ($sx + $c.BrandX), $BRAND_WIDTH)
        $results += Report (($k.W -eq $CLOCK_WIDTH) -and ($k.X - $sx -eq $c.ClockX)) `
            ("{0} V1: clock {1} (want x {2}, w {3})" -f $name, (Fmt-Rect $k), ($sx + $c.ClockX), $CLOCK_WIDTH)

        # V2: the band runs from the inner edge of whatever sits at the left end to the inner
        # edge of whatever sits at the right end.
        $leftEdge = $sx; $rightEdge = $sx + $STRIP_W
        $lefts  = @(@($b, $k) | Where-Object { $_.X + $_.W / 2 -lt $sx + $STRIP_W / 2 })
        $rights = @(@($b, $k) | Where-Object { $_.X + $_.W / 2 -ge $sx + $STRIP_W / 2 })
        if ($lefts.Count)  { $leftEdge  = ($lefts  | ForEach-Object { $_.X + $_.W } | Measure-Object -Maximum).Maximum }
        if ($rights.Count) { $rightEdge = ($rights | ForEach-Object { $_.X }        | Measure-Object -Minimum).Minimum }
        $results += Report (($zone.X -eq $leftEdge) -and ($zone.X + $zone.W -eq $rightEdge)) `
            ("{0} V2: zone {1} spans {2}..{3} (want {4}..{5})" -f $name, (Fmt-Rect $zone), $zone.X, ($zone.X + $zone.W), $leftEdge, $rightEdge)
        $d = $zone.Drawn
        $same = ($null -ne $d) -and $d.X -eq $zone.X -and $d.Y -eq $zone.Y -and $d.W -eq $zone.W -and $d.H -eq $zone.H
        $results += Report $same ("{0} V2: zone drawn {1} == compiled {2}" -f $name, (Fmt-Rect $d), (Fmt-Rect $zone))

        # V3
        foreach ($pair in @(@("brand", $b), @("clock", $k))) {
            $w = $pair[1]
            $overlapX = ($zone.X -lt $w.X + $w.W) -and ($w.X -lt $zone.X + $zone.W)
            $results += Report (-not $overlapX) ("{0} V3: zone clear of the {1} {2}" -f $name, $pair[0], (Fmt-Rect $w))
        }
    }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
