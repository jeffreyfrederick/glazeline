# ──────────────────────────────────────────────────────────────────────
# Every side of every item drags (format 2 step 6, picture 24), without the window.
#
# The same drags resize_every_side made on screen, run through the editor's own code by the
# app's side-drag script (--side-drag-script / --side-drag-out, editor_side_script.h): the
# handle press, the drag and its end (the side rules, the strip and widget paths, the layout
# pass, the undo stack) and Undo. The app writes the layout file (as Save writes it) and
# every rect after each step.
#
# For every item (zones, containers, the brand, the clock and the strip itself) of the
# three shipped layouts and the Nested Sidebar fixture, and each of its four sides:
#   H  — a press on that side (2 px inside it; the strip: 4 px outside) starts that side's
#        handle (the hover itself is checked on screen in resize_every_side.ps1);
#   IN — the side dragged far inward stops at the minimum: the item is never under 24 px,
#        the side moved, and every other edge stayed within 1 px (edges that touch the side
#        across a shared edge, and the insides of the item and of that neighbor, may move);
#   OUT— the side dragged 320 px outward: nothing gets under 24 px and every other edge stays;
#   U  — after each drag, Undo gives back the file byte for byte (a drag that changed
#        nothing must leave the file as it was).
# Check names are resize_every_side's. Runs on a fresh copy of assets.
# ──────────────────────────────────────────────────────────────────────

# -Layouts "A,B" runs only those layouts (default: all four); -Items "r0,brand" only those items.
param([string]$Layouts, [string]$Items)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "resize_every_side_nowindow"
$exe     = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
$MIN_PX  = 24      # LayoutCompile::kMinItemPx
$TOL     = 1       # px an edge that stays may differ by (resize_every_side's screen rounding)
$OUT_BY  = 320     # px the outward drag goes
$IN_PAST = 40      # px past the opposite side the inward drag goes
$INSET   = 2       # px inside the side the press lands
$OUTSIDE = 4       # px outside the strip its handles are grabbed
$HANDLES = @{ left = 7; right = 3; top = 1; bottom = 5 }    # EditorHandle W, E, N, S
$WIDGET_SIDE = @{ left = 1; top = 2; right = 3; bottom = 4 }   # 1 + ItemSide
$STRIP_AXIS  = @{ right = 1; bottom = 2; left = 3; top = 4 }
$SIDES = @("left", "right", "top", "bottom")
$gaps  = [ordered]@{ "Ticker" = 0; "Ticker with Alerts" = 0; "Dashboard" = 4; "Nested Sidebar + Dashboard" = 6 }
# Nested's content has a 6 px gap and the strip none, so the content stays an item of its own.
$apart = @{ "Nested Sidebar + Dashboard" = $true }

$data = New-AssetsCopy -Name $scenarioName
Copy-Item (Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json") (Join-Path $data "profiles")
$runDir = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "_runs\$scenarioName"))
if (Test-Path $runDir) { Remove-Item -Recurse -Force $runDir }
New-Item -ItemType Directory -Path $runDir | Out-Null

# Runs one list through the app: every step's @{ What; Rects (the Snap shape); Json (bytes) }.
function Run-Script([string]$tag, [string[]]$lines) {
    $list = Join-Path $runDir "$tag.txt"
    $out  = Join-Path $runDir $tag
    [System.IO.File]::WriteAllText($list, ($lines -join "`n") + "`n", [System.Text.UTF8Encoding]::new($false))
    $keep = $env:GLAZELINE_DATA_DIR
    try {
        $env:GLAZELINE_DATA_DIR = $data
        & $exe --side-drag-script $list --side-drag-out $out | Out-Null
        $code = $LASTEXITCODE
    } finally { $env:GLAZELINE_DATA_DIR = $keep }
    if ($code -ne 0) { throw "INFRA -- side-drag script exited $code ($tag)" }
    $steps = @()
    for ($i = 0; ; ++$i) {
        $txt = Join-Path $out ("{0:D4}.txt" -f $i)
        if (-not (Test-Path $txt)) { break }
        $t = Get-Content $txt -Encoding UTF8
        $steps += @{ What = $t[0]; Lines = $t; Rects = (Parse-Rects $t)
                     Json = [System.IO.File]::ReadAllBytes((Join-Path $out ("{0:D4}.json" -f $i))) }
    }
    if ($steps.Count -ne @($lines | Where-Object { $_ }).Count) { throw "INFRA -- $tag wrote $($steps.Count) of $($lines.Count) steps" }
    return ,$steps
}

# The rects of one step, as resize_every_side's Snap reads them from the trace. With $ref (the
# step before, parsed), where they show against it: a left or top strip drag scrolls the view
# so the strip's other edge stays put, as on screen, so they move back by the scroll it made.
function Parse-Rects([string[]]$lines, $ref = $null) {
    $rects = @{}; $chrome = @{}; $zoom = 1.0
    $sx = 0; $sy = 0
    foreach ($line in $lines) { if ($line -match 'strip-size .* scroll=(-?\d+),(-?\d+)') { $sx = [int]$Matches[1]; $sy = [int]$Matches[2] } }
    $dx = $(if ($ref) { $sx - $ref.ScrollX } else { 0 }); $dy = $(if ($ref) { $sy - $ref.ScrollY } else { 0 })
    foreach ($line in $lines) {
        $line = [regex]::Replace($line, ' x=(-?\d+) y=(-?\d+) ', { param($m) " x=$([int]$m.Groups[1].Value - $dx) y=$([int]$m.Groups[2].Value - $dy) " })
        if ($line -match 'zone-rect idx=(\d+) zone="([^"]*)" parent=(-?\d+) slot=(-?\d+) main=\S+ cw=\S+ ch=\S+ x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) span=(\d+x\d+)') {
            $rects[[int]$Matches[1]] = @{ Key = "r$($Matches[1])"; Zone = $Matches[2]; Parent = [int]$Matches[3]
                                          X = [int]$Matches[5]; Y = [int]$Matches[6]; W = [int]$Matches[7]; H = [int]$Matches[8]
                                          Span = $Matches[9] }
        } elseif ($line -match 'chrome-rect which=(brand|clock) stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') {
            $chrome[$Matches[1]] = @{ Key = $Matches[1]; Zone = ""; Parent = 0
                                      X = [int]$Matches[2]; Y = [int]$Matches[3]; W = [int]$Matches[4]; H = [int]$Matches[5] }
        } elseif ($line -match 'strip-size .* zoom=([\d.]+)') {
            $zoom = [double]$Matches[1]
        }
    }
    $items = @{}
    foreach ($k in $rects.Keys) { $items["r$k"] = $rects[$k] }
    foreach ($k in $chrome.Keys) { if ($chrome[$k].W -gt 0) { $items[$k] = $chrome[$k] } }
    return @{ Items = $items; Zoom = $zoom; ScrollX = $sx; ScrollY = $sy }
}

# ── The checks, as resize_every_side made them ──
function Edge($r, [string]$side) {
    switch ($side) { "left" { $r.X } "right" { $r.X + $r.W } "top" { $r.Y } "bottom" { $r.Y + $r.H } }
}
function Opposite([string]$side) { @{ left = "right"; right = "left"; top = "bottom"; bottom = "top" }[$side] }
function Inside($inner, $outer) {
    return ($inner.X -ge $outer.X - $TOL) -and ($inner.Y -ge $outer.Y - $TOL) -and
           ($inner.X + $inner.W -le $outer.X + $outer.W + $TOL) -and ($inner.Y + $inner.H -le $outer.Y + $outer.H + $TOL)
}
function Overlap1D([int]$a0, [int]$a1, [int]$b0, [int]$b1) { return [Math]::Min($a1, $b1) - [Math]::Max($a0, $b0) }

# Which edges may move when $key's $side moves: the side itself, the facing side of anything
# across it (within $gap px, overlapping along it), and every edge on that axis of anything
# inside the item or inside such a neighbor (they lay out again). The strip: everything on
# that axis is inside it.
function Free-Edges($snap, [string]$key, [string]$side, [int]$gap) {
    $items = $snap.Items
    $me = $items[$key]
    $axisX = $side -eq "left" -or $side -eq "right"
    $free = @{ "$key/$side" = $true }
    $e = Edge $me $side
    $holders = @($key)
    foreach ($k in $items.Keys) {
        if ($k -eq $key) { continue }
        $o = $items[$k]
        $oe = Edge $o (Opposite $side)
        $along = $(if ($axisX) { Overlap1D $me.Y ($me.Y + $me.H) $o.Y ($o.Y + $o.H) } else { Overlap1D $me.X ($me.X + $me.W) $o.X ($o.X + $o.W) })
        if ([Math]::Abs($oe - $e) -le $gap + $TOL -and $along -gt $TOL -and -not (Inside $me $o)) {
            $free["$k/$(Opposite $side)"] = $true
            $holders += $k
        }
    }
    foreach ($h in $holders) {
        foreach ($k in $items.Keys) {
            if ($k -eq $h -or -not (Inside $items[$k] $items[$h])) { continue }
            foreach ($s in $(if ($axisX) { @("left", "right") } else { @("top", "bottom") })) { $free["$k/$s"] = $true }
        }
    }
    return $free
}
# Edges that moved but may not: "key/side a -> b" lines.
function Moved-Edges($before, $after, $free) {
    $bad = @()
    foreach ($k in $before.Items.Keys) {
        if (-not $after.Items.ContainsKey($k)) { $bad += "$k gone"; continue }
        foreach ($s in $SIDES) {
            if ($free.ContainsKey("$k/$s")) { continue }
            $a = Edge $before.Items[$k] $s; $b = Edge $after.Items[$k] $s
            if ([Math]::Abs($a - $b) -gt $TOL) { $bad += "$k/$s $a -> $b" }
        }
    }
    return $bad
}
# Anything that changed size and is now under the minimum (canvas px).
function Under-Min($before, $after) {
    $lim = [Math]::Floor($MIN_PX * $after.Zoom) - $TOL
    $bad = @()
    foreach ($k in $after.Items.Keys) {
        $a = $after.Items[$k]
        if ($k -eq "r0") { continue }
        $b = $before.Items[$k]
        if ($null -ne $b -and $b.W -eq $a.W -and $b.H -eq $a.H) { continue }
        if ($a.W -lt $lim -or $a.H -lt $lim) { $bad += "$k $($a.W)x$($a.H)" }
    }
    return $bad
}
function Name-Of($snap, [string]$key) {
    $r = $snap.Items[$key]
    if ($key -eq "r0") { return "strip" }
    if ($r.Zone) { return $r.Zone }
    if ($key -like "r*") { return "container $key" }
    return $key
}
function Same-Bytes([byte[]]$a, [byte[]]$b) {
    return ($a.Length -eq $b.Length) -and [System.Linq.Enumerable]::SequenceEqual($a, $b)
}
function Sorted-Keys($snap) {
    return @($snap.Items.Keys | Sort-Object { if ($_ -like "r*") { [int]$_.Substring(1) } else { 1000 } })
}

$results = @()
$drags = 0
try {
    $layoutList = @(foreach ($l in $gaps.Keys) { if (-not $Layouts -or ($Layouts -split ',') -contains $l) { $l } })
    # 1. Every layout as it loads: its items and their rects.
    $first = Run-Script "start" @($layoutList | ForEach-Object { "layout`t$_" })
    # 2. Every side of every item: press, drag in, Undo, drag out, Undo.
    $lines = @(); $plan = @()
    for ($li = 0; $li -lt $layoutList.Count; ++$li) {
        $layout = $layoutList[$li]
        $snap = $first[$li].Rects
        $lines += "layout`t$layout"; $plan += @{ Kind = "layout"; Layout = $layout }
        foreach ($key in (Sorted-Keys $snap)) {
            if ($Items -and ($Items -split ',') -notcontains $key) { continue }
            $r = $snap.Items[$key]
            $d = $(if ($key -eq "r0") { -$OUTSIDE } else { $INSET })   # the strip's handles sit outside it
            foreach ($side in $SIDES) {
                $ext = $(if ($side -eq "left" -or $side -eq "right") { $r.W } else { $r.H })
                foreach ($dir in @("in", "out")) {
                    $move = $(if ($dir -eq "in") { -($ext + $IN_PAST) } else { $OUT_BY })
                    $lines += "drag`t$key`t$side`t$d`t$move"; $plan += @{ Kind = "drag"; Layout = $layout; Key = $key; Side = $side; Dir = $dir }
                    $lines += "undo";                         $plan += @{ Kind = "undo" }
                }
            }
        }
    }
    $steps = Run-Script "drags" $lines

    $base = $null; $prev = $null
    for ($i = 0; $i -lt $plan.Count; ++$i) {
        $p = $plan[$i]; $s = $steps[$i]
        if ($p.Kind -eq "layout") {
            $base = $s.Json; $prev = $s.Rects
            $script:contentApart = [bool]$apart[$p.Layout]
            Write-Host "-- $($p.Layout)"
            continue
        }
        if ($p.Kind -eq "undo") { $prev = $s.Rects; continue }
        ++$drags
        $layout = $p.Layout; $key = $p.Key; $side = $p.Side; $dir = $p.Dir
        $before = $prev; $after = Parse-Rects $s.Lines $prev
        $name = Name-Of $before $key
        $isStrip = $key -eq "r0"

        # H: the press on that side started its handle (once per side, from the inward drag).
        $hv = @(0, 0, 0)
        if ($s.What -match 'press zone=(\d+) widget=(\d+) strip=(\d+)') { $hv = @([int]$Matches[1], [int]$Matches[2], [int]$Matches[3]) }
        if ($dir -eq "in") {
            $want = $(if ($isStrip) { $hv[2] -eq $STRIP_AXIS[$side] } elseif ($key -like "r*") { $hv[0] -eq $HANDLES[$side] } else { $hv[1] -eq $WIDGET_SIDE[$side] })
            $results += Report $want ("{0} {1} {2}: handle shows (press {3})" -f $layout, $name, $side, ($hv -join ","))
        }

        $free = Free-Edges $before $key $side $gaps[$layout]
        # A layout whose content keeps its own gap or padding is an item of its own beside the
        # brand and clock (not joined to the strip): their inner sides move its edge, and what
        # it holds moves with it.
        $inner = ($key -eq "brand" -and $side -eq "right") -or ($key -eq "clock" -and $side -eq "left")
        if ($script:contentApart -and $inner) {
            foreach ($k in $before.Items.Keys) {
                if ($k -like "r*" -and $k -ne "r0") { $free["$k/left"] = $true; $free["$k/right"] = $true }
            }
        }
        # A grid item whose edge took or gave back cells: the grid places its items again.
        $bi = $before.Items[$key]; $ai = $after.Items[$key]
        if ($bi.Span -and $ai.Span -and $bi.Span -ne $ai.Span) {
            foreach ($k in $before.Items.Keys) {
                if ($before.Items[$k].Parent -ne $bi.Parent -or $k -eq "r0") { continue }
                foreach ($e in $SIDES) { $free["$k/$e"] = $true }
            }
        }
        $bad = @(Moved-Edges $before $after $free)
        $under = @(Under-Min $before $after)
        $e0 = Edge $before.Items[$key] $side; $e1 = Edge $after.Items[$key] $side
        $moved = [Math]::Abs($e1 - $e0) -gt $TOL
        $ok = ($bad.Count -eq 0) -and ($under.Count -eq 0) -and ($dir -eq "out" -or $moved)
        $results += Report $ok ("{0} {1} {2} {3}: side {4} -> {5}{6}{7}" -f $layout, $name, $side, $dir, $e0, $e1,
            $(if ($bad.Count) { "; moved: " + ($bad -join ", ") } else { "" }),
            $(if ($under.Count) { "; under 24: " + ($under -join ", ") } else { "" }))

        # U: the file after the drag, then after Undo, against the file as it loaded. A drag
        # that changed nothing (held at a limit) leaves the file as it was.
        $u = $steps[$i + 1]
        if (Same-Bytes $s.Json $base) {
            if ($moved) { $results += Report $false ("{0} {1} {2} {3}: the side moved but the file did not change" -f $layout, $name, $side, $dir) }
            continue
        }
        $same = Same-Bytes $u.Json $base
        $results += Report $same ("{0} {1} {2} {3}: Undo gives back the file ({4})" -f $layout, $name, $side, $dir, $u.What)
    }
} catch {
    Write-Host "  ERROR $_"
    $results += $false
}

$passes = @($results | Where-Object { $_ }).Count
Write-Host "drags: $drags"
if ($passes -eq $results.Count -and $drags -gt 0) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count), $drags drags"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count), $drags drags"; exit 1
