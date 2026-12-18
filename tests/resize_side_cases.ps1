# ──────────────────────────────────────────────────────────────────────
# Side drags that the rules single out (format 2 step 6), on a copy of assets:
#   V1 — Ticker with Alerts: dragging the top of headlines (Fill) down makes its height
#        Fixed with Space on top; the bottom stays.
#   V2 — Ticker: dragging the shared side of headlines (Fill) and the clock (Fixed) makes
#        headlines Fixed and gives the clock its new width; the clock's right edge stays.
#   V3 — Ticker with Alerts: dragging the shared side of alerts (Fixed) and headlines (Fill)
#        gives alerts its new width and headlines stays Fill.
#   V4 — Dashboard: dragging the bottom of headlines up moves its bottom, not its top.
#   V5 — Ticker: with the strip selected, its right handle sits outside the strip, so the
#        clock does not cover it; dragging it out widens the strip and the clock follows.
#   V6 — Ticker: dragging the strip's left handle out widens it and its right edge stays.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "resize_side_cases"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$TOL     = 1
$DRAG    = 40     # screen px each drag moves
$INSET   = 2      # px inside a side the press lands
$OUTSIDE = 4      # px outside the strip its handles are grabbed

$data = New-AssetsCopy -Name $scenarioName

function Zone([string]$id) {
    $l = Last-Line "zone-rect idx=\d+ zone=`"$id`""
    $null = $l -match 'idx=(\d+) .* x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    return [pscustomobject]@{ Idx = [int]$Matches[1]; X = [int]$Matches[2]; Y = [int]$Matches[3]; W = [int]$Matches[4]; H = [int]$Matches[5] }
}
function Strip {
    $l = Last-Line 'zone-rect idx=0 '
    $null = $l -match 'x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    return [pscustomobject]@{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
}
function Clock {
    $l = Last-Line 'chrome-rect which=clock'
    $null = $l -match 'x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    return [pscustomobject]@{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
}
function Item($j, [string]$key) {
    foreach ($i in $j.strip.items) {
        if ($i.zone -eq $key -or $i.widget -eq $key) { return $i }
        if ($i.items) { foreach ($k in $i.items) { if ($k.zone -eq $key) { return $k } } }
    }
    return $null
}
function Hover-Strip {
    $l = Last-Line 'handle-hover zone=\d+ widget=\d+ strip=(\d+)'
    if ($l -and $l -match 'strip=(\d+)') { return [int]$Matches[1] }
    return 0
}
function Move-Pointer([int]$x, [int]$y) {
    [SmokeP]::PostMessageW($script:ctx.Hwnd, 0x0200, [IntPtr]0, (MakeLParam $x $y)) | Out-Null
    Sync-Editor -Hwnd $script:ctx.Hwnd
}

# V1, V3 — Ticker with Alerts
$script:ctx = Boot-Shipped "Ticker with Alerts" $data
try {
    $path = Profile-Path $data "Ticker with Alerts"
    $h0 = Zone "headlines"
    Select-RectIdx -Hwnd $ctx.Hwnd -Idx $h0.Idx
    $h0 = Zone "headlines"
    $x = $h0.X + [int]($h0.W / 2); $y = $h0.Y + $INSET
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $x -Y0 $y -X1 $x -Y1 ($y + 16)
    $h1 = Zone "headlines"
    $j = Save-And-Read $path
    $hl = Item $j "headlines"
    $fixed = $hl.height -is [ValueType]
    $space = $hl.margin -and $hl.margin.top -gt 0
    $results += Report ($fixed -and $space -and ($h1.Y -gt $h0.Y) -and [Math]::Abs(($h1.Y + $h1.H) - ($h0.Y + $h0.H)) -le $TOL) `
        ("V1: headlines top {0} -> {1}, bottom {2} -> {3}; height '{4}', margin top '{5}'" -f `
            $h0.Y, $h1.Y, ($h0.Y + $h0.H), ($h1.Y + $h1.H), $hl.height, $hl.margin.top)
    Post-Command $CMD_UNDO

    $a0 = Zone "alerts"
    Select-RectIdx -Hwnd $ctx.Hwnd -Idx $a0.Idx
    $a0 = Zone "alerts"
    $x = $a0.X + $a0.W - $INSET; $y = $a0.Y + [int]($a0.H / 2)
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $x -Y0 $y -X1 ($x + $DRAG) -Y1 $y
    $j = Save-And-Read $path
    $al = Item $j "alerts"; $hl = Item $j "headlines"
    $results += Report (($al.width -gt 240) -and ($null -eq $hl.width -or $hl.width -eq "fill")) `
        ("V3: alerts width {0}, headlines width '{1}' (Fill)" -f $al.width, $hl.width)
    Post-Command $CMD_UNDO
} finally { Stop-Editor -Ctx $script:ctx }

# V2, V5, V6 — Ticker
$script:ctx = Boot-Shipped "Ticker" $data
try {
    $path = Profile-Path $data "Ticker"
    $h0 = Zone "headlines"; $c0 = Clock
    Select-RectIdx -Hwnd $ctx.Hwnd -Idx $h0.Idx
    $h0 = Zone "headlines"; $c0 = Clock
    $x = $h0.X + $h0.W - $INSET; $y = $h0.Y + [int]($h0.H / 2)
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $x -Y0 $y -X1 ($x - $DRAG) -Y1 $y
    $c1 = Clock
    $j = Save-And-Read $path
    $hl = Item $j "headlines"; $cl = Item $j "clock"
    $results += Report (($hl.width -is [ValueType]) -and ($cl.width -gt 140) -and
                        [Math]::Abs(($c1.X + $c1.W) - ($c0.X + $c0.W)) -le $TOL) `
        ("V2: headlines width '{0}', clock width {1}, clock right {2} -> {3}" -f $hl.width, $cl.width, ($c0.X + $c0.W), ($c1.X + $c1.W))
    Post-Command $CMD_UNDO

    Select-RectIdx -Hwnd $ctx.Hwnd -Idx 0
    $s0 = Strip
    $x = $s0.X + $s0.W + $OUTSIDE; $y = $s0.Y + [int]($s0.H / 2)
    Move-Pointer $x $y
    $hover = Hover-Strip
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $x -Y0 $y -X1 ($x + $DRAG) -Y1 $y
    $s1 = Strip; $c1 = Clock
    $results += Report (($hover -eq 1) -and ($s1.W -gt $s0.W) -and ($s1.X -eq $s0.X) -and
                        [Math]::Abs(($c1.X + $c1.W) - ($s1.X + $s1.W)) -le $TOL) `
        ("V5: right handle outside (hover {0}); strip w {1} -> {2}, left {3} -> {4}; clock right {5}, strip right {6}" -f `
            $hover, $s0.W, $s1.W, $s0.X, $s1.X, ($c1.X + $c1.W), ($s1.X + $s1.W))
    Post-Command $CMD_UNDO
    Post-Command 42     # Fit to window: Undo puts the size back, not the view

    Select-RectIdx -Hwnd $ctx.Hwnd -Idx 0
    $s0 = Strip
    $x = $s0.X - $OUTSIDE; $y = $s0.Y + [int]($s0.H / 2)
    Move-Pointer $x $y
    $hover = Hover-Strip
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $x -Y0 $y -X1 ($x - $DRAG) -Y1 $y
    $s1 = Strip
    $results += Report (($hover -eq 3) -and ($s1.X -lt $s0.X) -and
                        [Math]::Abs(($s1.X + $s1.W) - ($s0.X + $s0.W)) -le $TOL) `
        ("V6: left handle (hover {0}); left {1} -> {2}, right {3} -> {4}" -f $hover, $s0.X, $s1.X, ($s0.X + $s0.W), ($s1.X + $s1.W))
} finally { Stop-Editor -Ctx $script:ctx }

# V4 — Dashboard
$script:ctx = Boot-Shipped "Dashboard" $data
try {
    $h0 = Zone "headlines"
    Select-RectIdx -Hwnd $ctx.Hwnd -Idx $h0.Idx
    $h0 = Zone "headlines"
    $x = $h0.X + [int]($h0.W / 2); $y = $h0.Y + $h0.H - $INSET
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $x -Y0 $y -X1 $x -Y1 ($y - 16)
    $h1 = Zone "headlines"
    $results += Report (($h1.Y + $h1.H -lt $h0.Y + $h0.H - 8) -and [Math]::Abs($h1.Y - $h0.Y) -le $TOL) `
        ("V4: headlines bottom {0} -> {1}, top {2} -> {3}" -f ($h0.Y + $h0.H), ($h1.Y + $h1.H), $h0.Y, $h1.Y)
} finally { Stop-Editor -Ctx $script:ctx }

$passes = @($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
