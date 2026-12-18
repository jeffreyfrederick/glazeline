# ──────────────────────────────────────────────────────────────────────
# Every side's handle shows on screen (format 2 step 6, picture 24).
#
# The drags themselves (every side of every item: the side moves, the 24 px minimum holds,
# every other edge stays, Undo gives back the file) run without the window, through the
# editor's own code, in resize_every_side_nowindow.ps1. What needs the window stays here:
#   H — with the item selected, the pointer on that side (2 px inside it; the strip: 4 px
#       outside it) shows that side's handle (the handle-hover trace).
# In each of the three shipped layouts and the Nested Sidebar fixture, every side of one item
# of each kind: the strip (its right handle sits next to the clock), the first zone, the
# first container inside the strip, the brand and the clock (where they show).
#
# Runs on a fresh copy of assets (tests\_runs\resize_every_side_data).
# ──────────────────────────────────────────────────────────────────────

# -Layouts "A,B" runs only those layouts (default: all four).
param([string]$Layouts)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "resize_every_side"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$INSET   = 2       # px inside the side the pointer goes
$OUTSIDE = 4       # px outside the strip its handles are found
$HANDLES = @{ left = 7; right = 3; top = 1; bottom = 5 }    # EditorHandle W, E, N, S
$WIDGET_SIDE = @{ left = 1; top = 2; right = 3; bottom = 4 }   # 1 + ItemSide
$STRIP_AXIS  = @{ right = 1; bottom = 2; left = 3; top = 4 }

$data = New-AssetsCopy -Name $scenarioName
Copy-Item (Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json") (Join-Path $data "profiles")

# The newest compiled rects (screen space): @{ Items = @{ key = @{Key; Zone; Parent; X; Y; W; H} } }
function Snap {
    $lines = Get-Content $script:tracePath -Encoding UTF8
    $rects = @{}; $chrome = @{}
    foreach ($line in $lines) {
        if ($line -match 'zone-rect idx=(\d+) zone="([^"]*)" parent=(-?\d+) slot=(-?\d+) main=\S+ cw=\S+ ch=\S+ x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') {
            $i = [int]$Matches[1]
            if ($i -eq 0) { $rects = @{} }
            $rects[$i] = @{ Key = "r$i"; Zone = $Matches[2]; Parent = [int]$Matches[3]
                            X = [int]$Matches[5]; Y = [int]$Matches[6]; W = [int]$Matches[7]; H = [int]$Matches[8] }
        } elseif ($line -match 'chrome-rect which=(brand|clock) stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') {
            $chrome[$Matches[1]] = @{ Key = $Matches[1]; Zone = ""; Parent = 0
                                      X = [int]$Matches[2]; Y = [int]$Matches[3]; W = [int]$Matches[4]; H = [int]$Matches[5] }
        }
    }
    $items = @{}
    foreach ($k in $rects.Keys) { $items["r$k"] = $rects[$k] }
    foreach ($k in $chrome.Keys) { if ($chrome[$k].W -gt 0) { $items[$k] = $chrome[$k] } }
    return @{ Items = $items }
}
function Hover-Line {
    $m = Last-Line 'handle-hover zone=(\d+) widget=(\d+) strip=(\d+)'
    if ($m -and $m -match 'handle-hover zone=(\d+) widget=(\d+) strip=(\d+)') { return @([int]$Matches[1], [int]$Matches[2], [int]$Matches[3]) }
    return @(0, 0, 0)
}
function Move-Pointer([int]$x, [int]$y) {
    [SmokeP]::PostMessageW($script:ctx.Hwnd, 0x0200, [IntPtr]0, (MakeLParam $x $y)) | Out-Null
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
function Select-Item([string]$key, $snap) {
    if ($key -like "r*") { Select-RectIdx -Hwnd $script:ctx.Hwnd -Idx ([int]$key.Substring(1)); return }
    # Esc clears the selection first: a second click on the same spot would pick the item
    # under the selected one.
    Press-Key -Hwnd $script:ctx.Hwnd -Vk 0x1B
    Sync-Editor -Hwnd $script:ctx.Hwnd
    $c = $snap.Items[$key]
    Click-At -Hwnd $script:ctx.Hwnd -X ($c.X + [int]($c.W / 2)) -Y ($c.Y + [int]($c.H / 2))
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
function Name-Of($snap, [string]$key) {
    $r = $snap.Items[$key]
    if ($key -eq "r0") { return "strip" }
    if ($r.Zone) { return $r.Zone }
    if ($key -like "r*") { return "container $key" }
    return $key
}

# H for every side of one item.
function Test-Handles([string]$layout, [string]$key) {
    Select-Item $key (Snap)
    $s0 = Snap
    $r = $s0.Items[$key]
    $name = Name-Of $s0 $key
    $isStrip = $key -eq "r0"
    $mx = $r.X + [int]($r.W / 2); $my = $r.Y + [int]($r.H / 2)
    $d = $(if ($isStrip) { -$OUTSIDE } else { $INSET })   # the strip's handles sit outside it
    foreach ($side in @("left", "right", "top", "bottom")) {
        switch ($side) {
            "left"   { $x = $r.X + $d;        $y = $my }
            "right"  { $x = $r.X + $r.W - $d; $y = $my }
            "top"    { $x = $mx; $y = $r.Y + $d }
            "bottom" { $x = $mx; $y = $r.Y + $r.H - $d }
        }
        Move-Pointer $x $y
        $hv = Hover-Line
        $want = $(if ($isStrip) { $hv[2] -eq $STRIP_AXIS[$side] } elseif ($key -like "r*") { $hv[0] -eq $HANDLES[$side] } else { $hv[1] -eq $WIDGET_SIDE[$side] })
        $script:results += Report $want ("{0} {1} {2}: handle shows (hover {3})" -f $layout, $name, $side, ($hv -join ","))
    }
}

function Test-Layout([string]$layout) {
    $script:ctx = Boot-Shipped $layout $data
    try {
        $snap = Snap
        $rs = @($snap.Items.Values | Where-Object { $_.Key -like "r*" } | Sort-Object { [int]$_.Key.Substring(1) })
        $keys = @("r0")
        $zone = @($rs | Where-Object { $_.Zone } | Select-Object -First 1)
        if ($zone.Count) { $keys += $zone[0].Key }
        # A container inside the strip: a rect other than the strip that holds another rect.
        $box = @($rs | Where-Object { $p = $_; $p.Key -ne "r0" -and -not $p.Zone -and
                                      @($rs | Where-Object { "r$($_.Parent)" -eq $p.Key }).Count -gt 0 } | Select-Object -First 1)
        if ($box.Count) { $keys += $box[0].Key }
        foreach ($w in @("brand", "clock")) { if ($snap.Items.ContainsKey($w)) { $keys += $w } }
        foreach ($key in $keys) { Test-Handles $layout $key }
    } finally { Stop-Editor -Ctx $script:ctx }
}

try {
    foreach ($l in @("Ticker", "Ticker with Alerts", "Dashboard", "Nested Sidebar + Dashboard")) {
        if ($Layouts -and ($Layouts -split ',') -notcontains $l) { continue }
        Test-Layout $l
    }
} catch {
    Write-Host "  ERROR $_"
    $results += $false
}

$passes = @($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count -and $results.Count -gt 0) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
