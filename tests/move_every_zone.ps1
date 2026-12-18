# ──────────────────────────────────────────────────────────────────────
# Moves every zone past every other zone, the brand and the clock on screen, in all three
# shipped layouts, and checks that nothing is lost. All 37 moves run here for the checks
# that need the window: the drag starting with the real cursor, C3 pixels, C4 Undo / Redo.
# The checks that compare layout output (order, C1, C2, C5) run for every move without the
# window in move_every_zone_nowindow.ps1, under the same names; here they run only for a
# handful of moves, one or more per layout and the trickiest drags ($KEEP_*):
#   Ticker              the brand to the other end
#   Ticker with Alerts  alerts' Move right / Move left walk, alerts dragged onto headlines,
#                       the clock to the other end
#   Dashboard           the top row's walk, weather onto alerts (two places along the row),
#                       weather onto headlines (out of the row, down into the strip),
#                       headlines onto markets (up into the row, between two zones)
#
# Each layout runs on a fresh copy of assets (tests\_runs\move_every_zone_data); assets are
# never written. Moves use the editor's own commands:
#   Tool row  — every child of every row or column (zones and containers) walks with Move
#               left / Move right through every slot of its parent and back.
#   Drag      — every zone is dragged onto every other zone with the real cursor, then
#               undone. Every one must move: the dragged zone lands in the target's
#               container, just past the target (the strip is a container too).
#   Widgets   — the brand and the clock, where shown, switch to the other end of the strip
#               (inspector Left end / Right end), then undone.
# After every move:
#   C1 the same zones (count and ids) are on the strip;
#   C2 every zone is wider and taller than 0 and shows (unless the status line says it has
#      no room);
#   C3 every zone shows text (bright pixels inside the part of it that shows);
#   C4 Undo brings back exactly the layout before the move (every zone-rect line), and for a
#      tool row move Redo brings back the moved one;
#   C5 Save writes the same zones (ids and roles) and every other key unchanged, with
#      the strip (format 2) naming every zone once in the order the editor shows; loading the
#      saved file again (layout dump) gives the same tree.
# Reads the zone-rect / zone-drawn / chrome-rect / tool-rect / segment-rect traces and
# screen pixels.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "move_every_zone"
$LAYOUTS      = @("Ticker", "Ticker with Alerts", "Dashboard")
$MIN_TEXT_PX  = 40      # bright pixels that mean "text is drawn" (a short word is several hundred)
$WM_COMMAND   = 0x0111
$CMD_SAVE     = 9
$CMD_UNDO     = 12
$CMD_REDO     = 13
$CHANGE_WAIT_MS = 3000  # longest wait for a move's new layout to reach the trace
$NO_CHANGE_WAIT_MS = 1200  # a drag that is refused changes nothing; wait this long for it
$POLL_MS      = 25      # poll interval
$SETTLE_POLLS = 120     # polls for a move's tween to finish (x POLL_MS)
$exe = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
# The moves that also run the layout checks here (order, C1, C2, C5); every move runs them
# in move_every_zone_nowindow.ps1. Walks by the child's signature (a zone id, or a
# container's sorted zone ids); drags as "from>onto".
$KEEP_WALKS   = @{ "Ticker with Alerts" = @("alerts"); "Dashboard" = @("[alerts,markets,weather]") }
$KEEP_DRAGS   = @{ "Ticker with Alerts" = @("alerts>headlines")
                   "Dashboard" = @("weather>alerts", "weather>headlines", "headlines>markets") }
$KEEP_WIDGETS = @{ "Ticker" = @("brand"); "Ticker with Alerts" = @("clock") }

$script:full   = $true   # this move runs the layout checks too (see $KEEP_*)
$script:fails  = New-Object System.Collections.Generic.List[string]
$script:checks = 0
$script:moves  = @{ tool = 0; drag = 0; widget = 0; dragRefused = 0 }

function Fail([string]$text) { $script:fails.Add($text); Write-Host "  FAIL  $text" }
# A check's name: its text without what was seen (move_every_zone_nowindow names its checks
# the same way). GLAZELINE_LIST_CHECKS=1 prints every check's name.
function Check-Name([string]$text) {
    if ($text -match '^(.* C[23]): (\S+) ')            { return "$($Matches[1]) $($Matches[2])" }
    if ($text -match '^(.* C4): (Undo|Redo) ')         { return "$($Matches[1]) $($Matches[2].ToLower())" }
    if ($text -match '^(.* C5): saved zones')          { return "$($Matches[1]) zones" }
    if ($text -match '^(.* C5): a key other')          { return "$($Matches[1]) keys" }
    if ($text -match '^(.* C5): saved order')          { return "$($Matches[1]) order" }
    if ($text -match '^(.* C5): reloaded tree')        { return "$($Matches[1]) reload" }
    if ($text -match '^(.* C1):')                      { return $Matches[1] }
    if ($text -match '^(.*): order \[')                { return "$($Matches[1]): order" }
    if ($text -match '^(.*): (brand|clock) at x ')     { return "$($Matches[1]): $($Matches[2]) moved" }
    return $text
}
function Check([bool]$ok, [string]$text) {
    ++$script:checks
    if ($env:GLAZELINE_LIST_CHECKS -eq "1") { Write-Host ("  check {0} {1}" -f $(if ($ok) { "PASS" } else { "FAIL" }), (Check-Name $text)) }
    if (-not $ok) { Fail $text }
}

# ── Trace, read incrementally (the file grows through the run) ──
$script:lines = New-Object System.Collections.Generic.List[string]
$script:pos = 0; $script:partial = ""
function Sync-Trace {
    if (-not (Test-Path $script:tracePath)) { return }
    $fs = [System.IO.File]::Open($script:tracePath, 'Open', 'Read', 'ReadWrite')
    try {
        if ($fs.Length -lt $script:pos) { $script:pos = 0 }
        $fs.Seek($script:pos, 'Begin') | Out-Null
        $buf = New-Object byte[] ($fs.Length - $script:pos)
        $n = $fs.Read($buf, 0, $buf.Length)
        $script:pos += $n
    } finally { $fs.Dispose() }
    $text = $script:partial + [System.Text.Encoding]::UTF8.GetString($buf, 0, $n)
    $parts = $text -split "`n"
    $script:partial = $parts[-1]
    for ($i = 0; $i -lt $parts.Count - 1; ++$i) { $script:lines.Add($parts[$i].TrimEnd("`r")) }
}

$RECT_RE   = 'zone-rect idx=(\d+) zone="([^"]*)" parent=(-?\d+) slot=(-?\d+) main=(\S+) cw=(\S+) ch=(\S+) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
$DRAWN_RE  = 'zone-drawn idx=(\d+) zone="([^"]*)" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) vis_x=(-?\d+) vis_w=(\d+)'
$CHROME_RE = 'chrome-rect which=(brand|clock) stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'

# The newest complete layout block at or after trace line $From: @{ Zones; Brand; Clock;
# Key; End } (Key: every zone-rect line plus the widget rects, for exact compares), or $null.
function Read-Layout([int]$From = 0) {
    Sync-Trace
    for ($i = $script:lines.Count - 1; $i -ge $From; --$i) {
        if ($script:lines[$i] -notmatch 'zone-rect idx=0 ') { continue }
        $l = Parse-Block $i
        if ($null -ne $l) { return $l }   # else the newest block is still being written
    }
    return $null
}
function Parse-Block([int]$start) {
    $zones = @{}; $brand = $null; $clock = $null; $keys = @(); $done = $false
    for ($i = $start; $i -lt $script:lines.Count; ++$i) {
        $l = $script:lines[$i]
        if ($l -match $RECT_RE) {
            $k = [int]$Matches[1]
            if ($k -eq 0 -and $i -ne $start) { break }
            $zones[$k] = @{ Idx = $k; Zone = $Matches[2]; Parent = [int]$Matches[3]; Slot = [int]$Matches[4]
                            Main = $Matches[5]; X = [int]$Matches[8]; Y = [int]$Matches[9]
                            W = [int]$Matches[10]; H = [int]$Matches[11]; Drawn = $null; Leaf = $true }
            $keys += ($l -replace '^.*zone-rect ', '')
        } elseif ($l -match $DRAWN_RE) {
            $zones[[int]$Matches[1]].Drawn = @{ X = [int]$Matches[3]; Y = [int]$Matches[4]; W = [int]$Matches[5]
                                               H = [int]$Matches[6]; VisX = [int]$Matches[7]; VisW = [int]$Matches[8] }
        } elseif ($l -match $CHROME_RE) {
            $r = @{ X = [int]$Matches[2]; Y = [int]$Matches[3]; W = [int]$Matches[4]; H = [int]$Matches[5] }
            if ($Matches[1] -eq "brand") { $brand = $r } else { $clock = $r; $done = $true }
            $keys += ("{0} {1},{2} {3}x{4}" -f $Matches[1], $r.X, $r.Y, $r.W, $r.H)
            if ($done) { break }
        }
    }
    if (-not $done) { return $null }
    foreach ($z in $zones.Values) { if ($z.Parent -ge 0 -and $zones.ContainsKey($z.Parent)) { $zones[$z.Parent].Leaf = $false } }
    $list = @($zones.Keys | Sort-Object | ForEach-Object { $zones[$_] })
    return @{ Zones = $list; Brand = $(if ($brand -and $brand.W -gt 0) { $brand }); Clock = $(if ($clock -and $clock.W -gt 0) { $clock })
              Key = ($keys -join "`n") }
}
function Is-Settled($layout) {
    if ($null -eq $layout) { return $false }
    foreach ($z in $layout.Zones) {
        if (-not $z.Leaf -or -not $z.Zone) { continue }
        $d = $z.Drawn
        if ($null -eq $d -or [Math]::Abs($d.X - $z.X) -gt 1 -or [Math]::Abs($d.Y - $z.Y) -gt 1 -or
            [Math]::Abs($d.W - $z.W) -gt 1 -or [Math]::Abs($d.H - $z.H) -gt 1) { return $false }
    }
    return $true
}
# Wait for a layout different from $Before (when given) to appear after line $From and
# settle. Returns the settled layout, or the newest one read.
function Wait-Layout([int]$From, $Before = $null, [int]$WaitMs = $CHANGE_WAIT_MS) {
    $deadline = [DateTime]::Now.AddMilliseconds($WaitMs)
    $l = $null
    while ([DateTime]::Now -lt $deadline) {
        Start-Sleep -Milliseconds $POLL_MS
        $l = Read-Layout $From
        if ($null -ne $l -and ($null -eq $Before -or $l.Key -ne $Before.Key)) { break }
        $l = $null
    }
    if ($null -eq $l) { return (Read-Layout 0) }
    for ($t = 0; $t -lt $SETTLE_POLLS -and -not (Is-Settled $l); ++$t) {
        Start-Sleep -Milliseconds $POLL_MS
        $l = Read-Layout $From
    }
    return $l
}
function Mark { Sync-Trace; return $script:lines.Count }
function Command([int]$cmd) { [SmokeP]::PostMessageW($script:ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null }
# $label is a pattern: the move tools say up / down in a Stacked container.
function Click-Tool([string]$label) {
    $pat = "tool-rect label=`"(?:$label)`" x=(\d+) y=(\d+) w=(\d+) h=(\d+)"
    $m = $null
    for ($i = $script:lines.Count - 1; $i -ge 0; --$i) { if ($script:lines[$i] -match $pat) { $m = $Matches.Clone(); break } }
    if ($null -eq $m) { throw "INFRA -- no tool-rect for '$label'" }
    Click-At -Hwnd $script:ctx.Hwnd -X ([int]$m[1] + [int]([int]$m[3] / 2)) -Y ([int]$m[2] + [int]([int]$m[4] / 2))
}
function First-Match([string]$pat, [int]$From = 0) {
    Sync-Trace
    for ($i = $From; $i -lt $script:lines.Count; ++$i) { if ($script:lines[$i] -match $pat) { return $Matches.Clone() } }
    return $null
}
function Latest-Match([string]$pat, [int]$From = 0) {
    Sync-Trace
    for ($i = $script:lines.Count - 1; $i -ge $From; --$i) { if ($script:lines[$i] -match $pat) { return $Matches.Clone() } }
    return $null
}

# A child's identity across moves: a zone's id, or a container's zone ids.
function Sig($layout, $z) {
    if ($z.Leaf) { return $z.Zone }
    $ids = @()
    $stack = @($z.Idx)
    while ($stack.Count) {
        $p = $stack[0]; $stack = @($stack | Select-Object -Skip 1)
        foreach ($c in $layout.Zones) { if ($c.Parent -eq $p) { if ($c.Leaf) { $ids += $c.Zone } else { $stack += $c.Idx } } }
    }
    return "[" + (($ids | Sort-Object) -join ",") + "]"
}
function Find-Sig($layout, [string]$sig) {
    foreach ($z in $layout.Zones) { if ($z.Parent -ge 0 -and (Sig $layout $z) -eq $sig) { return $z } }
    return $null
}
function Leaves($layout) { return @($layout.Zones | Where-Object { $_.Leaf -and $_.Zone }) }
# Parent's signature and the sibling order (signatures, by slot) for a child.
function Siblings($layout, $z) {
    return @($layout.Zones | Where-Object { $_.Parent -eq $z.Parent } | Sort-Object { $_.Slot } | ForEach-Object { Sig $layout $_ })
}

# ── The checks after a move ──
function Check-Layout([string]$label, $layout) {
    if ($null -eq $layout) { Fail "$label C1: no layout in the trace"; return }
    $ids = @(Leaves $layout | ForEach-Object { $_.Zone } | Sort-Object)
    if ($script:full) { Check (($ids -join ",") -eq ($script:origIds -join ",")) ("$label C1: zones [{0}] (want [{1}])" -f ($ids -join ","), ($script:origIds -join ",")) }
    $note = Latest-Match 'status-note text="([^"]*)"'
    foreach ($z in (Leaves $layout)) {
        $d = $z.Drawn
        $shows = $z.W -gt 0 -and $z.H -gt 0 -and $null -ne $d -and $d.VisW -gt 0
        if (-not $shows) {
            if (-not $script:full) { continue }
            $noRoom = $null -ne $note -and $note[1] -match ([regex]::Escape($z.Zone) + '( and \d+ more zones?)? ha(s|ve) no room')
            Check $noRoom ("$label C2: {0} is {1}x{2}, shows {3} px and the status line does not say it has no room" -f $z.Zone, $z.W, $z.H, $(if ($d) { $d.VisW } else { "-" }))
            continue
        }
        $px = Get-ZoneTextPixels -Hwnd $script:ctx.Hwnd -Zone $z -Enough $MIN_TEXT_PX
        Check ($px -ge $MIN_TEXT_PX) ("$label C3: {0} shows {1} px of text (want >= {2})" -f $z.Zone, $px, $MIN_TEXT_PX)
        if ($px -lt $MIN_TEXT_PX) {   # keep a picture and the trace's end to see why
            $n = $script:fails.Count
            Capture-Window -Hwnd $script:ctx.Hwnd -OutPath (Join-Path $PSScriptRoot "_runs\${scenarioName}_c3_$n.png") | Out-Null
            Sync-Trace
            $script:lines | Select-Object -Last 80 | Set-Content (Join-Path $PSScriptRoot "_runs\${scenarioName}_c3_$n.txt")
            Write-Host ("    zone {0} x={1} y={2} w={3} h={4} vis_x={5} vis_w={6}" -f $z.Zone, $z.X, $z.Y, $z.W, $z.H, $z.Drawn.VisX, $z.Drawn.VisW)
        }
    }
}

# The profile file's object with the given keys removed, as compact JSON.
function Json-Without($obj, [string[]]$drop) {
    $copy = $obj | ConvertTo-Json -Depth 50 | ConvertFrom-Json
    foreach ($k in $drop) { $copy.PSObject.Properties.Remove($k) }
    return ($copy | ConvertTo-Json -Depth 50 -Compress)
}
# The zones of a saved (format 2) strip or container, in order.
function Layout-Leaves($node) {
    $out = @()
    foreach ($c in $node.items) {
        if ($c.PSObject.Properties.Name -contains "zone") { $out += $c.zone }
        elseif ($c.PSObject.Properties.Name -contains "items") { $out += Layout-Leaves $c }
    }
    return $out
}
# Load a data folder in dump mode (no window) and return this layout's tree as
# "parent|zone" lines, one per rect.
function Dump-Tree([string]$dataDir, [string]$profileName) {
    $out = Join-Path $PSScriptRoot "_runs\${scenarioName}_dump"
    if (Test-Path $out) { Remove-Item -Recurse -Force $out }
    New-Item -ItemType Directory -Path $out | Out-Null
    $keep = @{}
    foreach ($v in @("GLAZELINE_EDITOR_MODE", "GLAZELINE_INSPECTOR_TRACE", "GLAZELINE_TRACE_LOG", "GLAZELINE_DEBUG_OVERLAY",
                     "GLAZELINE_TEST_NO_AUTOFIT", "GLAZELINE_HOVER_TRACE", "GLAZELINE_DRAG_TRACE")) {
        $keep[$v] = [Environment]::GetEnvironmentVariable($v); [Environment]::SetEnvironmentVariable($v, $null)
    }
    $env:GLAZELINE_LAYOUT_DUMP_DIR = $out
    try { & $exe | Out-Null }
    finally {
        Remove-Item env:GLAZELINE_LAYOUT_DUMP_DIR -ErrorAction SilentlyContinue
        foreach ($v in $keep.Keys) { [Environment]::SetEnvironmentVariable($v, $keep[$v]) }
    }
    foreach ($f in Get-ChildItem $out -File) {
        $lines = Get-Content $f.FullName
        if ($lines[0] -ne "profile: $profileName") { continue }
        # The dump's tree is rooted at the strip and lists the brand and clock as leaves
        # (widget=); the editor's tree has no widget items, so they are left out and the
        # parent indices renumbered over what is left.
        $recs = @($lines | Where-Object { $_ -match '^debug (\d+): (leaf|container \w+) d=\d+ parent=(-?\d+)( widget=\S+)?(?: zone=(\S+))?' } |
                  ForEach-Object { $null = $_ -match '^debug (\d+): (leaf|container \w+) d=\d+ parent=(-?\d+)( widget=\S+)?(?: zone=(\S+))?'
                                   [pscustomobject]@{ Idx = [int]$Matches[1]; Parent = [int]$Matches[3]; Widget = [bool]$Matches[4]; Zone = $Matches[5] } })
        $newIdx = @{}; $n = 0
        foreach ($r in $recs) { if (-not $r.Widget) { $newIdx[$r.Idx] = $n; ++$n } }
        return @($recs | Where-Object { -not $_.Widget } |
                 ForEach-Object { "{0}|{1}" -f $(if ($_.Parent -lt 0) { -1 } else { $newIdx[$_.Parent] }), $_.Zone })
    }
    return $null
}
function Check-Saved([string]$label, $layout, [string[]]$mayChange = @()) {
    if (-not $script:full) { return }
    $m = Mark
    Command $CMD_SAVE
    Sync-Editor -Hwnd $script:ctx.Hwnd
    $saved = Get-Content $script:profilePath -Raw | ConvertFrom-Json
    $zr = @($saved.zones | ForEach-Object { "{0}:{1}" -f $_.id, $_.role } | Sort-Object)
    Check (($zr -join ",") -eq ($script:origZoneRoles -join ",")) ("$label C5: saved zones [{0}] (want [{1}])" -f ($zr -join ","), ($script:origZoneRoles -join ","))
    $rest = Json-Without $saved (@("strip") + $mayChange)
    $want = Json-Without $script:baseSaved (@("strip") + $mayChange)
    Check ($rest -eq $want) "$label C5: a key other than the strip changed in the saved file"
    $fileLeaves = @(Layout-Leaves $saved.strip)
    $editorLeaves = @(Leaves $layout | ForEach-Object { $_.Zone })
    Check (($fileLeaves -join ",") -eq ($editorLeaves -join ",")) ("$label C5: saved order [{0}] (editor shows [{1}])" -f ($fileLeaves -join ","), ($editorLeaves -join ","))
    $tree = Dump-Tree $script:data $script:profileName
    $editorTree = @($layout.Zones | ForEach-Object { "{0}|{1}" -f $_.Parent, $_.Zone })
    Check ($null -ne $tree -and ($tree -join ";") -eq ($editorTree -join ";")) `
        ("$label C5: reloaded tree [{0}] (editor [{1}])" -f $(if ($tree) { $tree -join ";" } else { "none" }), ($editorTree -join ";"))
}

# Undo must bring back $pre exactly; returns the layout after it.
function Check-Undo([string]$label, $pre, $post) {
    $m = Mark
    Command $CMD_UNDO
    $u = Wait-Layout $m $post
    Check ($null -ne $u -and $u.Key -eq $pre.Key) "$label C4: Undo did not bring back the layout before the move"
    return $u
}

# ── Moves ──
function Tool-Move([string]$sig, [int]$dir) {
    $pre = Read-Layout 0
    $z = Find-Sig $pre $sig
    if ($null -eq $z) { Fail "tool: $sig not found"; return }
    $sibs = Siblings $pre $z
    $to = $z.Slot + $dir
    $want = [System.Collections.Generic.List[string]]::new([string[]]$sibs)
    $want[$z.Slot] = $sibs[$to]; $want[$to] = $sig
    $label = ("[{0}] tool {1} {2} slot {3}->{4}" -f $script:profileName, $sig, $(if ($dir -lt 0) { "left" } else { "right" }), $z.Slot, $to)
    Write-Host "  $label"
    ++$script:moves.tool
    Select-RectIdx -Hwnd $script:ctx.Hwnd -Idx $z.Idx
    $m = Mark
    Click-Tool $(if ($dir -lt 0) { "Move (?:left|up)" } else { "Move (?:right|down)" })
    Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_ESCAPE
    $post = Wait-Layout $m $pre
    $nz = Find-Sig $post $sig
    $got = $(if ($nz) { Siblings $post $nz } else { @() })
    if ($script:full) { Check ($null -ne $nz -and ($got -join " ") -eq ($want -join " ")) ("${label}: order [{0}] (want [{1}])" -f ($got -join " "), ($want -join " ")) }
    Check-Layout $label $post
    $u = Check-Undo $label $pre $post
    $m = Mark
    Command $CMD_REDO
    $r = Wait-Layout $m $u
    Check ($null -ne $r -and $r.Key -eq $post.Key) "$label C4: Redo did not bring back the moved layout"
    Check-Saved $label $r
}

function Visible-Center($layout, $z) {
    $x0 = $z.X; $x1 = $z.X + $z.W
    foreach ($w in @($layout.Brand, $layout.Clock)) {
        if ($null -eq $w -or $w.Y -ge $z.Y + $z.H -or $w.Y + $w.H -le $z.Y) { continue }
        if ($w.X -le $x0 -and $w.X + $w.W -gt $x0) { $x0 = $w.X + $w.W }
        if ($w.X + $w.W -ge $x1 -and $w.X -lt $x1) { $x1 = $w.X }
    }
    return @{ X = [int](($x0 + $x1) / 2); Y = $z.Y + [int]($z.H / 2) }
}

# What a drag of zone $a dropped on zone $b does in the editor (editor_input.cpp,
# Editor_FindDropLanding): $a lands in the deepest container under the pointer, which for a
# drop inside $b is $b's own container, before or after $b by $b's middle. Any container
# takes it, the strip included, so every such drag moves.
# Returns @{ Supported; T }: $T is the rect whose middle the drop has to pass.
function Drag-Plan($layout, $a, $b) {
    return @{ Supported = $true; T = $b }
}

function Drag-Move([string]$from, [string]$onto) {
    $pre = Read-Layout 0
    $a = Find-Sig $pre $from; $b = Find-Sig $pre $onto
    $plan = Drag-Plan $pre $a $b
    $supported = $plan.Supported; $t = $plan.T
    $label = "[{0}] drag {1} onto {2}{3}" -f $script:profileName, $from, $onto, $(if ($supported) { "" } else { " (refused by design)" })
    Write-Host "  $label"
    ++$script:moves.drag
    $pa = Visible-Center $pre $a; $pb = Visible-Center $pre $b; $pt = Visible-Center $pre $t
    # A drag reorders once the pointer passes a sibling's middle; drop a quarter of that
    # sibling past its middle, in the direction of travel, so the drop is never on the
    # boundary.
    if ([Math]::Abs($pt.X - $pa.X) -ge [Math]::Abs($pt.Y - $pa.Y)) {
        $pb.X = $pt.X + [Math]::Sign($pt.X - $pa.X) * [int]($t.W / 4)
    } else {
        $pb.Y = $pt.Y + [Math]::Sign($pt.Y - $pa.Y) * [int]($t.H / 4)
    }
    $m = Mark
    # The real cursor: a drag holds mouse capture, which posted messages cannot keep.
    Drag-RealMouse -Hwnd $script:ctx.Hwnd -X0 $pa.X -Y0 $pa.Y -X1 $pb.X -Y1 $pb.Y
    Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_ESCAPE
    $post = Wait-Layout $m $pre $NO_CHANGE_WAIT_MS
    $orderPre  = @(Leaves $pre  | ForEach-Object { "$($_.Zone)/$($_.Parent)/$($_.Slot)" }) -join ","
    $orderPost = @(Leaves $post | ForEach-Object { "$($_.Zone)/$($_.Parent)/$($_.Slot)" }) -join ","
    $entered = $null -ne (Latest-Match 'drag: mode-entered ' $m)
    Check $entered "${label}: the drag never started"
    Check-Layout $label $post
    if ($orderPre -eq $orderPost) {
        ++$script:moves.dragRefused
        $why = First-Match 'drag: cancel reason=(\S+)' $m
        $reason = $(if ($why) { $why[0] -replace '^.*drag: ', '' } else { "no drag cancel in the trace" })
        Write-Host "    (no move: $reason)"
        Check (-not $supported) "${label}: the editor supports this drag but nothing moved ($reason)"
        Check ($null -ne $why -and $why[1] -eq "drop-rejected") "${label}: refused as '$reason', not drop-rejected"
        if ($post.Key -ne $pre.Key) { $null = Check-Undo $label $pre $post }
        return
    }
    Write-Host "    $orderPre  ->  $orderPost"
    Check $supported "${label}: moved although the editor should refuse it"
    Check-Saved $label $post
    $null = Check-Undo $label $pre $post
}

function Widget-Flip([string]$which) {
    $pre = Read-Layout 0
    $w = $(if ($which -eq "brand") { $pre.Brand } else { $pre.Clock })
    if ($null -eq $w) { return }
    $label = "[{0}] {1} to the other end" -f $script:profileName, $which
    Write-Host "  $label"
    ++$script:moves.widget
    Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_ESCAPE
    $m = Mark
    Click-At -Hwnd $script:ctx.Hwnd -X ($w.X + [int]($w.W / 2)) -Y ($w.Y + [int]($w.H / 2))
    $seg = $null
    $deadline = [DateTime]::Now.AddMilliseconds($CHANGE_WAIT_MS)
    while ($null -eq $seg -and [DateTime]::Now -lt $deadline) {
        Start-Sleep -Milliseconds $POLL_MS
        $seg = Latest-Match 'segment-rect field=WidgetSide choice="(Left end|Right end)" chosen=0 zone="[^"]*" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)' $m
    }
    if ($null -eq $seg) { Fail "${label}: no Left end / Right end choice in the inspector"; return }
    $sel = Read-Layout 0
    $m = Mark
    Click-At -Hwnd $script:ctx.Hwnd -X ([int]$seg[2] + [int]([int]$seg[4] / 2)) -Y ([int]$seg[3] + [int]([int]$seg[5] / 2))
    Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_ESCAPE
    $post = Wait-Layout $m $sel
    $nw = $(if ($which -eq "brand") { $post.Brand } else { $post.Clock })
    Check ($null -ne $nw -and $nw.X -ne $w.X) ("${label}: {0} at x {1} (was {2})" -f $which, $(if ($nw) { $nw.X } else { "-" }), $w.X)
    Check-Layout $label $post
    Check-Saved $label $post   # the widgets' sides are in the strip
    $m = Mark
    Command $CMD_UNDO
    $u = Wait-Layout $m $post
    # Undo restores the layout; the widget may stay selected, which only the selected flag shows.
    Check ($null -ne $u -and $u.Key -eq $pre.Key) "$label C4: Undo did not bring back the layout before the move"
}

# ── Run ──
foreach ($profileName in $LAYOUTS) {
    $script:profileName = $profileName
    Write-Host "-- $profileName"
    $script:data = New-AssetsCopy -Name $scenarioName
    $script:profilePath = $null
    foreach ($f in Get-ChildItem (Join-Path $script:data "profiles") -Filter *.json) {
        $j = Get-Content $f.FullName -Raw | ConvertFrom-Json
        if ($j.name -eq $profileName) { $script:profilePath = $f.FullName }
    }
    if ($null -eq $script:profilePath) { Fail "INFRA: no layout named $profileName in assets"; continue }
    $slug = ($profileName -replace '[^A-Za-z0-9]+', '_')
    $script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.$slug.log"
    $script:lines.Clear(); $script:pos = 0; $script:partial = ""
    $env:GLAZELINE_HOVER_TRACE = "1"; $env:GLAZELINE_DRAG_TRACE = "1"
    $script:ctx = Boot-Editor -ProfileName $profileName -TracePath $script:tracePath -WindowW 1920 -WindowH 760 -NoOverlay -DataDir $script:data
    try {
        $start = Wait-Layout 0
        if (-not (Is-Settled $start)) { Fail "[$profileName] INFRA: the first layout never settled"; continue }
        Command $CMD_SAVE
        Sync-Editor -Hwnd $script:ctx.Hwnd
        $script:baseSaved = Get-Content $script:profilePath -Raw | ConvertFrom-Json
        $script:origZoneRoles = @($script:baseSaved.zones | ForEach-Object { "{0}:{1}" -f $_.id, $_.role } | Sort-Object)
        $script:origIds = @(Leaves $start | ForEach-Object { $_.Zone } | Sort-Object)
        Check-Layout "[$profileName] start" $start

        # Tool row: every child of every container with two or more children walks through
        # every slot and back.
        $children = @($start.Zones | Where-Object { $_.Parent -ge 0 })
        foreach ($c in $children) {
            $sibs = Siblings $start $c
            if ($sibs.Count -lt 2) { continue }
            $sig = Sig $start $c
            $script:full = @($KEEP_WALKS[$profileName]) -contains $sig
            $s0 = $c.Slot; $n = $sibs.Count
            for ($k = 0; $k -lt $s0; ++$k)          { Tool-Move $sig -1 }
            for ($k = 0; $k -lt $n - 1; ++$k)       { Tool-Move $sig +1 }
            for ($k = 0; $k -lt $n - 1 - $s0; ++$k) { Tool-Move $sig -1 }
        }
        $script:full = $true
        $back = Read-Layout 0
        Check ($back.Key -eq $start.Key) "[$profileName] after every walk the layout is not back where it started"

        # Drag: every zone onto every other zone, each undone.
        $ids = @(Leaves $start | ForEach-Object { $_.Zone })
        foreach ($a in $ids) { foreach ($b in $ids) {
            if ($a -eq $b) { continue }
            $script:full = @($KEEP_DRAGS[$profileName]) -contains "$a>$b"
            Drag-Move $a $b
        } }

        # Widgets: each one shown goes to the other end of the strip, then back by Undo.
        foreach ($w in @("brand", "clock")) { $script:full = @($KEEP_WIDGETS[$profileName]) -contains $w; Widget-Flip $w }
        $script:full = $true

        $alive = -not $script:ctx.Process.HasExited
        Check $alive "[$profileName] the editor stopped running"
    }
    finally {
        Stop-Editor -Ctx $script:ctx
        Remove-Item env:GLAZELINE_HOVER_TRACE, env:GLAZELINE_DRAG_TRACE -ErrorAction SilentlyContinue
    }
}

$total = $script:moves.tool + $script:moves.drag + $script:moves.widget
Write-Host ("moves: {0} (tool row {1}, drag {2} of which {3} refused, widgets {4}); checks: {5}" -f `
    $total, $script:moves.tool, $script:moves.drag, $script:moves.dragRefused, $script:moves.widget, $script:checks)
if ($script:fails.Count -eq 0 -and $total -gt 0) { Write-Output "PASS: $scenarioName -- $($script:checks) checks, $total moves"; exit 0 }
Write-Output "FAIL: $scenarioName -- $($script:fails.Count) of $($script:checks) checks failed, $total moves"
exit 1
