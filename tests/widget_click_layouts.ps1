# ──────────────────────────────────────────────────────────────────────
# A click inside the brand or the clock selects it, in every shipped layout, near its middle
# and near its inner edge, and even where a selected zone's or the strip's resize handle
# reaches into it (inside a widget the widget wins).
#
# Runs on a temporary copy of tests/fixtures/data with the shipped layouts (assets/profiles
# ticker, ticker-with-alerts, dashboard) and one test layout added ("Widget Handle Overlap":
# a Fill zone, then a 300 px Fixed zone beside the clock). Overlay off. Reads the chrome-rect,
# zone-rect and strip-size test traces; never saves.
#   V1 — Ticker: brand and clock, middle and inner edge.
#   V2 — Ticker with Alerts: the clock (the brand is hidden there).
#   V3 — Dashboard: brand and clock are hidden; put back with Add, each is then selected by a
#        click.
#   V4 — Ticker: with the strip selected, a click inside the clock next to the strip's right
#        handle selects the clock; the strip's width is unchanged.
#   V5 — Widget Handle Overlap: with the Fixed zone selected, a click inside the clock within
#        reach of the zone's right handle selects the clock; the zone keeps its width.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "widget_click_layouts"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$VK_OEM_6 = 0xDD   # ']' selects the first rect (the strip) when nothing is selected
$INNER_EDGE_PX = 2   # a click this far inside the widget's inner edge
$HANDLE_REACH_PX = 3 # inside the widget, well within a handle's 14 px hit square

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
foreach ($f in @("ticker.json", "ticker-with-alerts.json", "dashboard.json")) {
    Copy-Item (Join-Path $PSScriptRoot "..\assets\profiles\$f") (Join-Path $tmp "profiles\shipped-$f")
}
Set-Content (Join-Path $tmp "profiles\widget-handle-overlap.json") @'
{
  "name": "Widget Handle Overlap",
  "container_width": 1280,
  "container_height": 48,
  "zones": [
    { "role": "customer_view", "id": "ho_a", "layout_mode": "static" },
    { "role": "customer_view", "id": "ho_b", "layout_mode": "static" }
  ],
  "profile_layout": { "type": "row", "children": [ { "zone": "ho_a", "flex": 1 }, { "zone": "ho_b", "row_width": 300 } ] }
}
'@ -NoNewline
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-ChromeRect([string]$which) {
    $t = Select-String -Path $tracePath -Pattern "chrome-rect which=$which stored=(\d+) selected=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)" |
         Select-Object -Last 1
    if (-not $t) { return $null }
    $g = $t.Matches[0].Groups
    return @{ Selected = [int]$g[2].Value; X = [int]$g[3].Value; Y = [int]$g[4].Value; W = [int]$g[5].Value; H = [int]$g[6].Value }
}
function Get-AddRect([string]$label) {
    $t = Select-String -Path $tracePath -Encoding UTF8 -Pattern ('left-add label="' + $label + '" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') |
         Select-Object -Last 1
    if (-not $t) { return $null }
    $g = $t.Matches[0].Groups
    return @{ X = [int]$g[1].Value; Y = [int]$g[2].Value; W = [int]$g[3].Value; H = [int]$g[4].Value }
}
function Get-StripW {
    $t = Select-String -Path $tracePath -Pattern 'strip-size w=(\d+) h=(\d+) stored_w=(\d+) stored_h=(\d+) root_selected=(\d)' |
         Select-Object -Last 1
    $g = $t.Matches[0].Groups
    return @{ W = [int]$g[1].Value; Sel = [int]$g[5].Value }
}
function Click-Settle([int]$x, [int]$y) {
    Click-At -Hwnd $ctx.Hwnd -X $x -Y $y
    Sync-Editor -Hwnd $ctx.Hwnd
}
# Esc, then click the point; true when the widget is then selected.
function Clicks-Select([string]$which, [int]$x, [int]$y) {
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd
    Click-Settle $x $y
    $c = Get-ChromeRect $which
    return ($null -ne $c) -and $c.Selected -eq 1
}
# Middle and inner edge of a widget. The inner edge faces the zones: on the left end it is
# the right edge, on the right end the left edge.
function Check-Widget([string]$which, [int]$stripMidX) {
    $c = Get-ChromeRect $which
    if ($null -eq $c -or $c.W -le 0) { return @{ Ok = $false; Text = "$which not on the strip" } }
    $my = $c.Y + [int]($c.H / 2)
    $mid = Clicks-Select $which ($c.X + [int]($c.W / 2)) $my
    $rightEnd = ($c.X + $c.W / 2) -gt $stripMidX
    $ex = $(if ($rightEnd) { $c.X + $INNER_EDGE_PX } else { $c.X + $c.W - 1 - $INNER_EDGE_PX })
    $edge = Clicks-Select $which $ex $my
    return @{ Ok = ($mid -and $edge); Text = ("{0}: middle {1}, inner edge {2}" -f $which, $mid, $edge) }
}
function Boot([string]$profileName) {
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
    $c = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 900 -NoOverlay
    for ($t = 0; $t -lt 150; ++$t) {
        Start-Sleep -Milliseconds 20   # poll interval
        if ($null -ne (Get-ChromeRect "brand")) { break }
    }
    Sync-Editor -Hwnd $c.Hwnd
    return $c
}
function Strip-MidX {
    $t = Select-String -Path $tracePath -Pattern 'zone-rect idx=0 zone="" parent=-1 .* x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)' |
         Select-Object -Last 1
    $g = $t.Matches[0].Groups
    return [int]$g[1].Value + [int]([int]$g[3].Value / 2)
}

try {
    # V1, V4
    $ctx = Boot "Ticker"
    try {
        $mx = Strip-MidX
        $b = Check-Widget "brand" $mx; $c = Check-Widget "clock" $mx
        $results += Report ($b.Ok -and $c.Ok) ("V1: Ticker: {0}; {1}" -f $b.Text, $c.Text)

        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]$VK_OEM_6, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $s0 = Get-StripW
        $cl = Get-ChromeRect "clock"
        Click-Settle ($cl.X + $cl.W - 1 - $HANDLE_REACH_PX) ($cl.Y + [int]($cl.H / 2))
        $s1 = Get-StripW
        $ok = $s0.Sel -eq 1 -and (Get-ChromeRect "clock").Selected -eq 1 -and $s1.W -eq $s0.W
        $results += Report $ok ("V4: strip selected {0}; click by its handle selects the clock {1}; width {2} -> {3}" -f `
            $s0.Sel, (Get-ChromeRect "clock").Selected, $s0.W, $s1.W)
    } finally { Stop-Editor -Ctx $ctx }

    # V2
    $ctx = Boot "Ticker with Alerts"
    try {
        $c = Check-Widget "clock" (Strip-MidX)
        $br = Get-ChromeRect "brand"
        $results += Report ($c.Ok -and ($br.W -eq 0)) ("V2: Ticker with Alerts: {0}; brand hidden {1}" -f $c.Text, ($br.W -eq 0))
    } finally { Stop-Editor -Ctx $ctx }

    # V3
    $ctx = Boot "Dashboard"
    try {
        $hidden = ((Get-ChromeRect "brand").W -eq 0) -and ((Get-ChromeRect "clock").W -eq 0)
        foreach ($label in @("Brand", "Clock")) {
            $r = Get-AddRect $label
            if ($null -eq $r) { throw "V3 INFRA -- no Add $label button" }
            Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
            Sync-Editor -Hwnd $ctx.Hwnd
        }
        $mx = Strip-MidX
        $b = Check-Widget "brand" $mx; $c = Check-Widget "clock" $mx
        $results += Report ($hidden -and $b.Ok -and $c.Ok) ("V3: Dashboard: hidden at first {0}; {1}; {2}" -f $hidden, $b.Text, $c.Text)
        Capture-Window -Hwnd $ctx.Hwnd -OutPath (Join-Path $PSScriptRoot "_runs\$scenarioName.dashboard.png")
    } finally { Stop-Editor -Ctx $ctx }

    # V5
    $ctx = Boot "Widget Handle Overlap"
    try {
        $z0 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "ho_b"
        $cl = Get-ChromeRect "clock"
        $adjacent = [Math]::Abs(($z0.X + $z0.W) - $cl.X) -le 1
        Click-Settle ($cl.X + $HANDLE_REACH_PX) ($cl.Y + [int]($cl.H / 2))
        $z1 = Get-ZoneRect -TracePath $tracePath -Zone "ho_b"
        $ok = $adjacent -and (Get-ChromeRect "clock").Selected -eq 1 -and $z1.W -eq $z0.W -and $z1.Main -eq $z0.Main
        $results += Report $ok ("V5: zone beside the clock {0}; click by its handle selects the clock {1}; zone {2} -> {3} ({4})" -f `
            $adjacent, (Get-ChromeRect "clock").Selected, $z0.W, $z1.W, $z1.Main)
    } finally { Stop-Editor -Ctx $ctx }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
