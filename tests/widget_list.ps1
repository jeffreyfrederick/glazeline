# ──────────────────────────────────────────────────────────────────────
# The left list: a Zones group and a Widgets group (Brand, Clock). A widget that is not on
# the strip is not listed; the Add section shows a button for it instead, which puts it back.
#
# Runs on a temporary copy of tests/fixtures/data with one layout added ("Widget List None":
# a row of two zones, brand and clock both hidden). Reads the left-row / left-add,
# widget-strip and chrome-rect test traces; never saves.
#   V1 — Ticker Brand Clock Fixture: Zones lists the zones; Widgets lists Brand, Clock.
#   V2 — Its Add section is Zone, Container only.
#   V3 — Ticker With Alerts Fixture (brand hidden): Widgets lists Clock only.
#   V4 — Its Add section is Zone, Container, Brand.
#   V5 — Clicking the Clock row selects the clock.
#   V6 — The Add section's Brand puts the brand back: on the strip, selected, listed under
#        Widgets, and gone from Add.
#   V7 — Widget List None: no Widgets rows; Add is Zone, Container, Brand, Clock.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "widget_list"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
Set-Content (Join-Path $tmp "profiles\widget-list-none.json") @'
{
  "name": "Widget List None",
  "container_width": 1280,
  "container_height": 48,
  "zones": [
    { "role": "customer_view", "id": "wl_a", "layout_mode": "static" },
    { "role": "customer_view", "id": "wl_b", "layout_mode": "static" }
  ],
  "profile_layout": { "type": "row", "children": [ { "zone": "wl_a", "row_width": 400 }, { "zone": "wl_b", "flex": 1 } ] },
  "chrome": { "brand": { "visible": false }, "clock": { "visible": false } }
}
'@ -NoNewline
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
# The newest block of left-row / left-add lines: @{ Zones; Widgets; Add } (names in order,
# with each row's rect in Rows / AddRects by name).
function Get-LeftPanel {
    $blocks = @(); $cur = $null; $inBlock = $false; $sawAdd = $false
    foreach ($line in Get-Content $tracePath -Encoding UTF8) {
        $isRow = $line -match 'left-row group=(\w+) name="([^"]*)" selected=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
        $rowM = $Matches
        $isAdd = (-not $isRow) -and ($line -match 'left-add label="([^"]*)" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)')
        $addM = $Matches
        if ($isRow -or $isAdd) {
            if (-not $inBlock -or ($isRow -and $sawAdd)) {
                $cur = @{ Zones = @(); Widgets = @(); Add = @(); Rows = @{}; AddRects = @{} }
                $blocks += $cur; $sawAdd = $false
            }
            $inBlock = $true
            if ($isRow) {
                $r = @{ X = [int]$rowM[4]; Y = [int]$rowM[5]; W = [int]$rowM[6]; H = [int]$rowM[7]; Sel = [int]$rowM[3] }
                if ($rowM[1] -eq "widgets") { $cur.Widgets += $rowM[2] } else { $cur.Zones += $rowM[2] }
                $cur.Rows[$rowM[1] + ":" + $rowM[2]] = $r
            } else {
                $sawAdd = $true
                $cur.Add += $addM[1]
                $cur.AddRects[$addM[1]] = @{ X = [int]$addM[2]; Y = [int]$addM[3]; W = [int]$addM[4]; H = [int]$addM[5] }
            }
        } else { $inBlock = $false }
    }
    if ($blocks.Count -eq 0) { return $null }
    return $blocks[-1]
}
function Get-WidgetState([string]$which) {
    $t = Select-String -Path $tracePath -Encoding UTF8 -Pattern "widget-strip which=$which on_strip=(\d) stored=(\d+) text=`"([^`"]*)`" logo=`"([^`"]*)`"" |
         Select-Object -Last 1
    if (-not $t) { return $null }
    $g = $t.Matches[0].Groups
    return @{ OnStrip = [int]$g[1].Value; Stored = [int]$g[2].Value; Text = $g[3].Value; Logo = $g[4].Value }
}
function Get-ChromeSelected([string]$which) {
    $t = Select-String -Path $tracePath -Pattern "chrome-rect which=$which stored=\d+ selected=(\d)" | Select-Object -Last 1
    if (-not $t) { return -1 }
    return [int]$t.Matches[0].Groups[1].Value
}
function Click-Center($ctx, $r) {
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Boot([string]$profileName) {
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
    $c = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 900
    for ($t = 0; $t -lt 150; ++$t) {
        Start-Sleep -Milliseconds 20   # poll interval
        if ($null -ne (Get-LeftPanel)) { break }
    }
    return $c
}

try {
    # V1, V2
    $ctx = Boot "Ticker Brand Clock Fixture"
    try {
        $lp = Get-LeftPanel
        $results += Report (($lp.Zones.Count -ge 1) -and (($lp.Widgets -join ",") -eq "Brand,Clock")) `
            ("V1: zones '{0}', widgets '{1}'" -f ($lp.Zones -join ","), ($lp.Widgets -join ","))
        $results += Report (($lp.Add -join ",") -eq "Zone,Container") ("V2: add '{0}'" -f ($lp.Add -join ","))
    } finally { Stop-Editor -Ctx $ctx }

    # V3 - V6
    $ctx = Boot "Ticker With Alerts Fixture"
    try {
        $lp = Get-LeftPanel
        $results += Report ((($lp.Widgets -join ",") -eq "Clock") -and ($lp.Zones -contains "alerts")) `
            ("V3: zones '{0}', widgets '{1}'" -f ($lp.Zones -join ","), ($lp.Widgets -join ","))
        $results += Report (($lp.Add -join ",") -eq "Zone,Container,Brand") ("V4: add '{0}'" -f ($lp.Add -join ","))

        Click-Center $ctx $lp.Rows["widgets:Clock"]
        $results += Report ((Get-ChromeSelected "clock") -eq 1) "V5: the Clock row selects the clock"

        Click-Center $ctx $lp.AddRects["Brand"]
        $st = Get-WidgetState "brand"
        $lp2 = Get-LeftPanel
        $ok = ($null -ne $st) -and $st.OnStrip -eq 1 -and (Get-ChromeSelected "brand") -eq 1 -and
              (($lp2.Widgets -join ",") -eq "Brand,Clock") -and (($lp2.Add -join ",") -eq "Zone,Container")
        $results += Report $ok ("V6: Add Brand: on strip {0}, selected {1}, widgets '{2}', add '{3}'" -f `
            $(if ($st) { $st.OnStrip } else { "-" }), (Get-ChromeSelected "brand"), ($lp2.Widgets -join ","), ($lp2.Add -join ","))
    } finally { Stop-Editor -Ctx $ctx }

    # V7
    $ctx = Boot "Widget List None"
    try {
        $lp = Get-LeftPanel
        $results += Report (($lp.Widgets.Count -eq 0) -and (($lp.Add -join ",") -eq "Zone,Container,Brand,Clock")) `
            ("V7: widgets '{0}', add '{1}'" -f ($lp.Widgets -join ","), ($lp.Add -join ","))
    } finally { Stop-Editor -Ctx $ctx }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
