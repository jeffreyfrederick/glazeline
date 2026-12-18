# ──────────────────────────────────────────────────────────────────────
# Every move of move_every_zone, without the window: the same moves in all three shipped
# layouts, made on the saved layout file and checked through the app's own load, layout
# and save (no window, no input, no pixels).
#
# The moves, as move_every_zone makes them in the editor:
#   Tool row  — every child of every row or column (zones and containers) walks with Move
#               left / Move right through every slot of its parent and back. A move swaps
#               the child with its neighbor (Editor_MoveSelected).
#   Drag      — every zone dropped on every other zone, from the starting layout. The drop
#               point is the one move_every_zone drags to (a quarter of the target past its
#               middle, in the direction of travel); the landing follows the editor's rule
#               (Editor_FindDropLanding: the deepest container under the point, the edge band
#               beside a nested container, the middles of the items there) and the drop
#               takes the item out of its place and puts it in the new one, sizes kept.
#   Widgets   — the brand and the clock, where shown, go to the other end of the strip.
# Each moved layout is written as a layout file, compiled in dump mode
# (GLAZELINE_LAYOUT_DUMP_DIR at the strip's size), saved as Save writes it
# (GLAZELINE_RESAVE_DIR) and loaded again. After every move:
#   order the moved child sits where the move puts it among its siblings (tool row);
#   C1 the same zones (count and ids) are on the strip;
#   C2 every zone is wider and taller than 0 and some of it shows beside the brand and clock;
#   C5 Save writes the same zones (ids and roles) and every other key unchanged, with the
#      strip naming every zone once in the layout's order; loading the saved file again gives
#      the same tree as loading the moved one.
# The checks that need the window (C3 text pixels, C4 Undo / Redo, the drag starting with
# the real cursor) run in move_every_zone.ps1 on the moves it keeps on screen.
# GLAZELINE_LIST_CHECKS=1 prints every check's name.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "move_every_zone_nowindow"
$LAYOUTS       = @("Ticker", "Ticker with Alerts", "Dashboard")
$DROP_EDGE_PX  = 12.0   # kDropEdgeBandPx (editor_input.cpp); move_every_zone drags at 100% zoom
$exe = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
$listChecks = $env:GLAZELINE_LIST_CHECKS -eq "1"

$script:fails  = New-Object System.Collections.Generic.List[string]
$script:checks = 0
$script:moveCount  = @{ tool = 0; drag = 0; widget = 0 }

function Fail([string]$text) { $script:fails.Add($text); Write-Host "  FAIL  $text" }
# $name is the check's name (as move_every_zone names it); $text adds what was seen.
function Check([bool]$ok, [string]$name, [string]$text = "") {
    ++$script:checks
    if ($listChecks) { Write-Host ("  check {0} {1}" -f $(if ($ok) { "PASS" } else { "FAIL" }), $name) }
    if (-not $ok) { Fail ("$name $text".Trim()) }
}

# ── The app, without a window ──
$EDITOR_ENV = @("GLAZELINE_EDITOR_MODE", "GLAZELINE_INSPECTOR_TRACE", "GLAZELINE_TRACE_LOG", "GLAZELINE_DEBUG_OVERLAY",
                "GLAZELINE_TEST_NO_AUTOFIT", "GLAZELINE_HOVER_TRACE", "GLAZELINE_DRAG_TRACE")
function Run-App([string]$dataDir, [hashtable]$vars) {
    $keep = @{}
    foreach ($v in $EDITOR_ENV + @($vars.Keys) + @("GLAZELINE_DATA_DIR")) {
        $keep[$v] = [Environment]::GetEnvironmentVariable($v); [Environment]::SetEnvironmentVariable($v, $null)
    }
    try {
        $env:GLAZELINE_DATA_DIR = $dataDir
        foreach ($k in $vars.Keys) { [Environment]::SetEnvironmentVariable($k, [string]$vars[$k]) }
        & $exe | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "INFRA -- glazeline exited $LASTEXITCODE ($($vars.Keys -join ', '))" }
    } finally {
        foreach ($v in $keep.Keys) { [Environment]::SetEnvironmentVariable($v, $keep[$v]) }
    }
}
# Dump every layout in $dataDir at W x H: @{ <layout name> = @( rect ... ) }, rects in dump order:
# @{ Idx; Parent; Widget; Zone; X; Y; W; H; Container }.
function Dump-Layouts([string]$dataDir, [double]$w, [double]$h) {
    $out = Join-Path $dataDir "_dump"
    if (Test-Path $out) { Remove-Item -Recurse -Force $out }
    New-Item -ItemType Directory -Path $out | Out-Null
    Run-App $dataDir @{ GLAZELINE_LAYOUT_DUMP_DIR = $out; GLAZELINE_LAYOUT_DUMP_W = $w; GLAZELINE_LAYOUT_DUMP_H = $h }
    $res = @{}
    $re = '^debug (\d+): (?:container (\w+)|leaf) d=\d+ parent=(-?\d+)(?: widget=(\w+))?(?: zone=(\S+))?.*? outer=(-?[\d.]+),(-?[\d.]+),(-?[\d.]+),(-?[\d.]+)'
    foreach ($f in Get-ChildItem $out -File) {
        $lines = Get-Content $f.FullName
        $name = $lines[0] -replace '^profile: ', ''
        $res[$name] = @($lines | Where-Object { $_ -match $re } | ForEach-Object {
            $null = $_ -match $re
            @{ Idx = [int]$Matches[1]; Container = [bool]$Matches[2]; Parent = [int]$Matches[3]
               Widget = $Matches[4]; Zone = $Matches[5]
               X = [double]$Matches[6]; Y = [double]$Matches[7]; W = [double]$Matches[8]; H = [double]$Matches[9] } })
    }
    return $res
}
# Save every layout in $dataDir as Save writes it: @{ <file name> = <json text> }.
function Resave-Layouts([string]$dataDir) {
    $out = Join-Path $dataDir "_resave"
    if (Test-Path $out) { Remove-Item -Recurse -Force $out }
    Run-App $dataDir @{ GLAZELINE_RESAVE_DIR = $out }
    $res = @{}
    foreach ($f in Get-ChildItem $out -Filter *.json -File) {
        if ($f.Name -ne "_template.json") { $res[$f.Name] = Get-Content $f.FullName -Raw -Encoding UTF8 }
    }
    return $res
}
# Put exactly these layout files (name -> json text) and the template in the data folder.
function Set-Layouts([string]$dataDir, [hashtable]$files) {
    $pd = Join-Path $dataDir "profiles"
    Get-ChildItem $pd -Filter *.json -File | Where-Object { $_.Name -ne "_template.json" } | Remove-Item -Force
    foreach ($k in $files.Keys) { [System.IO.File]::WriteAllText((Join-Path $pd $k), $files[$k], [System.Text.UTF8Encoding]::new($false)) }
}

# ── The layout file as the editor's tree ──
function Clone($o) { return ($o | ConvertTo-Json -Depth 50 | ConvertFrom-Json) }
function Has([object]$o, [string]$k) { return $o.PSObject.Properties.Name -contains $k }
# Every rect the editor makes for a format 2 strip, in its order (the strip first, then its
# items depth first; brand and clock items are not rects): @{ Idx; Parent; Slot; Zone; Leaf;
# Item; Owner } where Owner is the items array holding the item and Item its index there.
function Tree($strip) {
    $nodes = New-Object System.Collections.Generic.List[object]
    $nodes.Add(@{ Idx = 0; Parent = -1; Slot = -1; Zone = ""; Leaf = $false; Node = $strip; Owner = $null; Item = -1 })
    function Walk($node, [int]$pidx) {
        $slot = 0
        $items = @($node.items)
        for ($i = 0; $i -lt $items.Count; ++$i) {
            $it = $items[$i]
            if (Has $it "widget") { continue }
            $leaf = Has $it "zone"
            $n = @{ Idx = $nodes.Count; Parent = $pidx; Slot = $slot; Zone = $(if ($leaf) { $it.zone } else { "" })
                    Leaf = $leaf; Node = $it; Owner = $node; Item = $i }
            $nodes.Add($n)
            ++$slot
            if (-not $leaf) { Walk $it $n.Idx }
        }
    }
    Walk $strip 0
    return ,$nodes.ToArray()
}
function Sig($tree, $n) {
    if ($n.Leaf) { return $n.Zone }
    $ids = @(); $stack = @($n.Idx)
    while ($stack.Count) {
        $p = $stack[0]; $stack = @($stack | Select-Object -Skip 1)
        foreach ($c in $tree) { if ($c.Parent -eq $p) { if ($c.Leaf) { $ids += $c.Zone } else { $stack += $c.Idx } } }
    }
    return "[" + (($ids | Sort-Object) -join ",") + "]"
}
function Find-Sig($tree, [string]$sig) { foreach ($n in $tree) { if ($n.Parent -ge 0 -and (Sig $tree $n) -eq $sig) { return $n } }; return $null }
function Siblings($tree, $n) { return @($tree | Where-Object { $_.Parent -eq $n.Parent } | Sort-Object { $_.Slot } | ForEach-Object { Sig $tree $_ }) }
function Leaf-Ids($tree) { return @($tree | Where-Object { $_.Leaf } | ForEach-Object { $_.Zone }) }
function Tree-Lines($tree) { return @($tree | ForEach-Object { "{0}|{1}" -f $_.Parent, $_.Zone }) }

# A compiled layout (dump rects) as the editor's tree: widget rects left out, parents
# renumbered; plus the widget rects. @{ Rects = @(@{Idx;Parent;Zone;Leaf;X;Y;W;H}); Brand; Clock }
function Compiled($rects) {
    $newIdx = @{}; $n = 0
    foreach ($r in $rects) { if (-not $r.Widget) { $newIdx[$r.Idx] = $n; ++$n } }
    $parents = @{}
    $list = @()
    foreach ($r in $rects) {
        if ($r.Widget) { continue }
        $p = $(if ($r.Parent -lt 0) { -1 } else { $newIdx[$r.Parent] })
        $parents[$p] = $true
        $list += @{ Idx = $newIdx[$r.Idx]; Parent = $p; Zone = $(if ($r.Zone) { $r.Zone } else { "" })
                    X = $r.X; Y = $r.Y; W = $r.W; H = $r.H; Container = $r.Container }
    }
    foreach ($r in $list) { $r.Leaf = -not $r.Container }
    $brand = $rects | Where-Object { $_.Widget -eq "brand" } | Select-Object -First 1
    $clock = $rects | Where-Object { $_.Widget -eq "clock" } | Select-Object -First 1
    return @{ Rects = $list; Brand = $brand; Clock = $clock }
}
# The part of a leaf beside the brand and clock: @{X0; X1} (canvas px).
function Shown($c, $r) {
    $x0 = $r.X; $x1 = $r.X + $r.W
    foreach ($w in @($c.Brand, $c.Clock)) {
        if ($null -eq $w -or $w.W -le 0 -or $w.Y -ge $r.Y + $r.H -or $w.Y + $w.H -le $r.Y) { continue }
        if ($w.X -le $x0 -and $w.X + $w.W -gt $x0) { $x0 = $w.X + $w.W }
        if ($w.X + $w.W -ge $x1 -and $w.X -lt $x1) { $x1 = $w.X }
    }
    return @{ X0 = $x0; X1 = $x1 }
}

# ── The checks after a move ──
function Check-Layout([string]$label, $c) {
    if ($null -eq $c) { Fail "$label C1: the layout did not compile"; return }
    $ids = @($c.Rects | Where-Object { $_.Leaf -and $_.Zone } | ForEach-Object { $_.Zone } | Sort-Object)
    Check (($ids -join ",") -eq ($script:origIds -join ",")) "$label C1" ("zones [{0}] (want [{1}])" -f ($ids -join ","), ($script:origIds -join ","))
    foreach ($z in @($c.Rects | Where-Object { $_.Leaf -and $_.Zone })) {
        $s = Shown $c $z
        Check ($z.W -gt 0 -and $z.H -gt 0 -and $s.X1 -gt $s.X0) "$label C2 $($z.Zone)" ("is {0}x{1}, shows {2} px" -f $z.W, $z.H, ($s.X1 - $s.X0))
    }
}
function Json-Without($obj, [string[]]$drop) {
    $copy = Clone $obj
    foreach ($k in $drop) { $copy.PSObject.Properties.Remove($k) }
    return ($copy | ConvertTo-Json -Depth 50 -Compress)
}
function Layout-Leaves($node) {
    $out = @()
    foreach ($c in $node.items) {
        if (Has $c "zone") { $out += $c.zone }
        elseif (Has $c "items") { $out += Layout-Leaves $c }
    }
    return $out
}
function Check-Saved([string]$label, $mv) {
    $saved = $mv.Saved
    if ($null -eq $saved) { Fail "$label C5: no saved file"; return }
    $zr = @($saved.zones | ForEach-Object { "{0}:{1}" -f $_.id, $_.role } | Sort-Object)
    Check (($zr -join ",") -eq ($script:origZoneRoles -join ",")) "$label C5 zones" ("saved zones [{0}] (want [{1}])" -f ($zr -join ","), ($script:origZoneRoles -join ","))
    Check ((Json-Without $saved @("strip", "name")) -eq (Json-Without $script:baseSaved @("strip", "name"))) "$label C5 keys" "a key other than the strip changed in the saved file"
    $fileLeaves = @(Layout-Leaves $saved.strip)
    $want = @(Leaf-Ids $mv.Tree)
    Check (($fileLeaves -join ",") -eq ($want -join ",")) "$label C5 order" ("saved order [{0}] (layout [{1}])" -f ($fileLeaves -join ","), ($want -join ","))
    $re = $(if ($mv.Reloaded) { (Tree-Lines $mv.Reloaded.Rects) -join ";" } else { "none" })
    $tl = $(if ($mv.Compiled) { (Tree-Lines $mv.Compiled.Rects) -join ";" } else { "none" })
    Check ($re -eq $tl) "$label C5 reload" ("reloaded tree [{0}] (loaded [{1}])" -f $re, $tl)
}

# ── Moves on the layout file ──
function Tool-Move($state, [string]$sig, [int]$dir) {
    $tree = Tree $state.strip
    $z = Find-Sig $tree $sig
    if ($null -eq $z) { return $null }
    $sibs = Siblings $tree $z
    $to = $z.Slot + $dir
    $want = [System.Collections.Generic.List[string]]::new([string[]]$sibs)
    $want[$z.Slot] = $sibs[$to]; $want[$to] = $sig
    $label = ("[{0}] tool {1} {2} slot {3}->{4}" -f $script:profileName, $sig, $(if ($dir -lt 0) { "left" } else { "right" }), $z.Slot, $to)
    $next = Clone $state
    $nt = Tree $next.strip
    $a = Find-Sig $nt $sig
    $b = @($nt | Where-Object { $_.Parent -eq $a.Parent -and $_.Slot -eq $to })[0]
    $items = @($a.Owner.items)
    $ia = $a.Item; $ib = $b.Item
    $tmp = $items[$ia]; $items[$ia] = $items[$ib]; $items[$ib] = $tmp
    $a.Owner.items = $items
    return @{ Kind = "tool"; Label = $label; State = $next; Sig = $sig; Want = @($want) }
}

function Visible-Center($c, $r) {
    $s = Shown $c $r
    return @{ X = ($s.X0 + $s.X1) / 2; Y = $r.Y + $r.H / 2 }
}
# Where the editor lands zone $from dropped on zone $onto (Editor_FindDropLanding), and the
# layout after the drop. $c is the starting layout compiled, $state its file.
function Drag-Move($state, $c, [string]$from, [string]$onto) {
    $label = "[{0}] drag {1} onto {2}" -f $script:profileName, $from, $onto
    $tree = Tree $state.strip
    $ra = @($c.Rects | Where-Object { $_.Leaf -and $_.Zone -eq $from })[0]
    $rb = @($c.Rects | Where-Object { $_.Leaf -and $_.Zone -eq $onto })[0]
    $pa = Visible-Center $c $ra; $pt = Visible-Center $c $rb
    $p = @{ X = $pt.X; Y = $pt.Y }
    if ([Math]::Abs($pt.X - $pa.X) -ge [Math]::Abs($pt.Y - $pa.Y)) { $p.X = $pt.X + [Math]::Sign($pt.X - $pa.X) * [Math]::Floor($rb.W / 4) }
    else                                                           { $p.Y = $pt.Y + [Math]::Sign($pt.Y - $pa.Y) * [Math]::Floor($rb.H / 4) }
    $dragIdx = $ra.Idx
    $inDragged = { param($i) for ($k = $i; $k -ge 0; $k = $c.Rects[$k].Parent) { if ($k -eq $dragIdx) { return $true } }; return $false }
    $contains = { param($d) $p.X -ge $d.X -and $p.X -lt $d.X + $d.W -and $p.Y -ge $d.Y -and $p.Y -lt $d.Y + $d.H }
    $depth = { param($i) $n = 0; for ($k = $c.Rects[$i].Parent; $k -ge 0; $k = $c.Rects[$k].Parent) { ++$n }; return $n }
    $best = -1
    foreach ($d in $c.Rects) {
        if ($d.Leaf -or (& $inDragged $d.Idx) -or -not (& $contains $d)) { continue }
        if ($best -lt 0 -or (& $depth $d.Idx) -gt (& $depth $best)) { $best = $d.Idx }
    }
    if ($best -lt 0) { return @{ Kind = "drag"; Label = $label; State = $null; Why = "no-landing" } }
    $typeOf = { param($i) $nd = $tree[$i].Node; if ((Has $nd "direction") -and $nd.direction -eq "stacked") { "column" } elseif (Has $nd "columns") { "grid" } else { "row" } }
    $destIdx = $best; $forced = -1
    $bb = $c.Rects[$best]
    if ($bb.Parent -ge 0) {
        $pty = & $typeOf $bb.Parent
        if ($pty -ne "grid") {
            $x = $pty -eq "row"
            $lo = $(if ($x) { $bb.X } else { $bb.Y }); $hi = $lo + $(if ($x) { $bb.W } else { $bb.H })
            $v = $(if ($x) { $p.X } else { $p.Y })
            $band = [Math]::Min($DROP_EDGE_PX, 0.25 * ($hi - $lo))
            if ($v -lt $lo + $band) { $destIdx = $bb.Parent; $forced = $tree[$best].Slot }
            elseif ($v -ge $hi - $band) { $destIdx = $bb.Parent; $forced = $tree[$best].Slot + 1 }
        }
    }
    $across = (& $typeOf $destIdx) -ne "column"
    $kids = @($tree | Where-Object { $_.Parent -eq $destIdx } | Sort-Object { $_.Slot })
    if ($forced -ge 0) { $land = $forced }
    else {
        $v = $(if ($across) { $p.X } else { $p.Y })
        $land = $kids.Count
        foreach ($k in $kids) {
            if ($k.Idx -eq $dragIdx) { continue }
            $r = $c.Rects[$k.Idx]
            $mid = $(if ($across) { $r.X + $r.W / 2 } else { $r.Y + $r.H / 2 })
            if ($v -lt $mid) { $land = $k.Slot; break }
        }
    }
    $srcIdx = $tree[$dragIdx].Parent; $fromSlot = $tree[$dragIdx].Slot
    if ($destIdx -eq $srcIdx -and ($land -eq $fromSlot -or $land -eq $fromSlot + 1)) {
        return @{ Kind = "drag"; Label = $label; State = $null; Why = "same-place" }
    }
    $to = $land
    if ($destIdx -eq $srcIdx -and $to -gt $fromSlot) { --$to }
    # The drop on the file: out of its place, into the landing before the item now at slot $to.
    $next = Clone $state
    $nt = Tree $next.strip
    $a = $nt[$dragIdx]; $dest = $nt[$destIdx]
    $moved = $a.Owner.items[$a.Item]
    $src = [System.Collections.Generic.List[object]]::new([object[]]@($a.Owner.items))
    $src.RemoveAt($a.Item)
    $a.Owner.items = $src.ToArray()
    $dn = $dest.Node
    $di = [System.Collections.Generic.List[object]]::new([object[]]@($dn.items))
    # Slot $to counts the destination's items without the brand and clock and without the
    # dragged one: find the file index of that slot.
    $slot = 0; $at = $di.Count
    for ($i = 0; $i -lt $di.Count; ++$i) {
        if (Has $di[$i] "widget") { continue }
        if ($slot -eq $to) { $at = $i; break }
        ++$slot
    }
    if ($at -eq $di.Count) {   # past the last zone: before a trailing widget item
        for ($i = $di.Count - 1; $i -ge 0 -and (Has $di[$i] "widget"); --$i) { $at = $i }
    }
    $di.Insert($at, $moved)
    $dn.items = $di.ToArray()
    return @{ Kind = "drag"; Label = $label; State = $next }
}

function Widget-Flip($state, $c, [string]$which) {
    $w = $(if ($which -eq "brand") { $c.Brand } else { $c.Clock })
    if ($null -eq $w -or $w.W -le 0) { return $null }
    $label = "[{0}] {1} to the other end" -f $script:profileName, $which
    $next = Clone $state
    $items = [System.Collections.Generic.List[object]]::new([object[]]@($next.strip.items))
    $i = -1
    for ($k = 0; $k -lt $items.Count; ++$k) { if ((Has $items[$k] "widget") -and $items[$k].widget -eq $which) { $i = $k } }
    $it = $items[$i]; $items.RemoveAt($i)
    if ($i -eq 0) { $items.Add($it) } else { $items.Insert(0, $it) }
    $next.strip.items = $items.ToArray()
    return @{ Kind = "widget"; Label = $label; State = $next; Which = $which; WasX = $w.X }
}

# ── Run ──
$runDir = Join-Path $PSScriptRoot "_runs\$scenarioName"
if (Test-Path $runDir) { Remove-Item -Recurse -Force $runDir }
New-Item -ItemType Directory -Path $runDir | Out-Null
$data = Join-Path $runDir "data"
Copy-Item (Join-Path $PSScriptRoot "..\assets") $data -Recurse
$shipped = @{}
foreach ($f in Get-ChildItem (Join-Path $data "profiles") -Filter *.json -File) {
    if ($f.Name -ne "_template.json") { $shipped[$f.Name] = Get-Content $f.FullName -Raw -Encoding UTF8 }
}
# The starting layouts as Save writes them (what move_every_zone saves first).
$baseFiles = Resave-Layouts $data

foreach ($profileName in $LAYOUTS) {
    $script:profileName = $profileName
    Write-Host "-- $profileName"
    $baseText = $null
    foreach ($k in $baseFiles.Keys) { if (($baseFiles[$k] | ConvertFrom-Json).name -eq $profileName) { $baseText = $baseFiles[$k] } }
    if ($null -eq $baseText) { Fail "INFRA: no layout named $profileName in assets"; continue }
    $script:baseSaved = $baseText | ConvertFrom-Json
    $script:origZoneRoles = @($script:baseSaved.zones | ForEach-Object { "{0}:{1}" -f $_.id, $_.role } | Sort-Object)
    $W = [double]$script:baseSaved.strip.width; $H = [double]$script:baseSaved.strip.height
    $slug = ($profileName -replace '[^A-Za-z0-9]+', '_')

    # Every move's layout file. Tool row moves follow each other (each walk continues from
    # the last move); drags and widget moves start from the starting layout.
    $start = Clone $script:baseSaved
    $startTree = Tree $start.strip
    $script:origIds = @(Leaf-Ids $startTree | Sort-Object)
    Set-Layouts $data @{ "mez_start.json" = ($start | ConvertTo-Json -Depth 50) }
    $startC = Compiled ((Dump-Layouts $data $W $H)[$profileName])

    $mvList = New-Object System.Collections.Generic.List[object]
    $state = $start
    foreach ($ch in @($startTree | Where-Object { $_.Parent -ge 0 })) {
        $sibs = Siblings $startTree $ch
        if ($sibs.Count -lt 2) { continue }
        $sig = Sig $startTree $ch
        $s0 = $ch.Slot; $n = $sibs.Count
        $steps = @(); for ($k = 0; $k -lt $s0; ++$k) { $steps += -1 }
        for ($k = 0; $k -lt $n - 1; ++$k) { $steps += 1 }
        for ($k = 0; $k -lt $n - 1 - $s0; ++$k) { $steps += -1 }
        foreach ($d in $steps) {
            $mv = Tool-Move $state $sig $d
            if ($null -eq $mv) { Fail "[$profileName] tool: $sig not found"; continue }
            $mvList.Add($mv); $state = $mv.State
        }
    }
    $walkEnd = $state
    $ids = @(Leaf-Ids $startTree)
    foreach ($a in $ids) { foreach ($b in $ids) { if ($a -ne $b) { $mvList.Add((Drag-Move $start $startC $a $b)) } } }
    foreach ($wname in @("brand", "clock")) { $mv = Widget-Flip $start $startC $wname; if ($mv) { $mvList.Add($mv) } }

    # Compile, save and reload them all at once.
    $files = @{}
    for ($i = 0; $i -lt $mvList.Count; ++$i) {
        $mv = $mvList[$i]
        if ($null -eq $mv.State) { continue }
        $mv.Name = "MEZ $slug $i"
        $mv.File = "mez_$i.json"
        $mv.State.name = $mv.Name
        $mv.Tree = Tree $mv.State.strip
        $files[$mv.File] = $mv.State | ConvertTo-Json -Depth 50
    }
    Set-Layouts $data $files
    $dumps = Dump-Layouts $data $W $H
    $saved = Resave-Layouts $data
    Set-Layouts $data $saved
    $reDumps = Dump-Layouts $data $W $H

    Check-Layout "[$profileName] start" $startC
    foreach ($mv in $mvList) {
        $label = $mv.Label
        Write-Host "  $label"
        ++$script:moveCount[$mv.Kind]
        if ($null -eq $mv.State) {
            Check $false "${label}: the editor supports this drag but nothing moved" "($($mv.Why))"
            continue
        }
        $cmp = $(if ($dumps.ContainsKey($mv.Name)) { Compiled $dumps[$mv.Name] } else { $null })
        $mv.Compiled = $cmp
        $mv.Saved = $(if ($saved.ContainsKey($mv.File)) { $saved[$mv.File] | ConvertFrom-Json } else { $null })
        $mv.Reloaded = $(if ($reDumps.ContainsKey($mv.Name)) { Compiled $reDumps[$mv.Name] } else { $null })
        if ($mv.Kind -eq "tool") {
            # The compiled layout's sibling order for the moved child.
            $got = @()
            if ($cmp) {
                $ct = @($cmp.Rects | ForEach-Object { $r = $_; @{ Idx = $r.Idx; Parent = $r.Parent; Zone = $r.Zone; Leaf = $r.Leaf } })
                $slots = @{}
                foreach ($r in $ct) { if (-not $slots.ContainsKey($r.Parent)) { $slots[$r.Parent] = 0 }; $r.Slot = $slots[$r.Parent]++ }
                $nz = Find-Sig $ct $mv.Sig
                if ($nz) { $got = Siblings $ct $nz }
            }
            Check (($got -join " ") -eq ($mv.Want -join " ")) "${label}: order" ("[{0}] (want [{1}])" -f ($got -join " "), ($mv.Want -join " "))
        } elseif ($mv.Kind -eq "widget") {
            $nw = $(if ($cmp) { if ($mv.Which -eq "brand") { $cmp.Brand } else { $cmp.Clock } })
            Check ($null -ne $nw -and $nw.X -ne $mv.WasX) "${label}: $($mv.Which) moved" ("at x {0} (was {1})" -f $(if ($nw) { $nw.X } else { "-" }), $mv.WasX)
        } else {
            $pre  = @($startTree | Where-Object { $_.Leaf } | ForEach-Object { "$($_.Zone)/$($_.Parent)/$($_.Slot)" }) -join ","
            $post = @($mv.Tree | Where-Object { $_.Leaf } | ForEach-Object { "$($_.Zone)/$($_.Parent)/$($_.Slot)" }) -join ","
            Write-Host "    $pre  ->  $post"
        }
        Check-Layout $label $cmp
        Check-Saved $label $mv
    }
    Check ((($walkEnd.strip | ConvertTo-Json -Depth 50 -Compress)) -eq (($start.strip | ConvertTo-Json -Depth 50 -Compress))) `
        "[$profileName] after every walk the layout is not back where it started"
}

$total = $script:moveCount.tool + $script:moveCount.drag + $script:moveCount.widget
Write-Host ("moves: {0} (tool row {1}, drag {2}, widgets {3}); checks: {4}" -f $total, $script:moveCount.tool, $script:moveCount.drag, $script:moveCount.widget, $script:checks)
if ($script:fails.Count -eq 0 -and $total -gt 0) { Write-Output "PASS: $scenarioName -- $($script:checks) checks, $total moves"; exit 0 }
Write-Output "FAIL: $scenarioName -- $($script:fails.Count) of $($script:checks) checks failed, $total moves"
exit 1
