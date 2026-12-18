# ──────────────────────────────────────────────────────────────────────
# The brand and clock as items of the strip: where they go when a chrome rect overlaps the
# other widget, what a strip too narrow for them says, and that the editor reads them at
# the width the strip was compiled at, also while the strip's edge is being dragged.
#
# Runs on a temporary copy of tests/fixtures/data with four layouts added (1280 x 48 unless
# named, brand 168 unless named):
#   "Wide Widgets"              280 wide, brand 160, clock 140 (300 px of widgets).
#   "Clock Rect Overlap Left"   the clock on the left end with a chrome rect at x 100 (over
#                               the brand, 0-168).
#   "Clock Rect Overlap Right"  the brand on the right end (1112-1280) and the clock's
#                               chrome rect at x 1050 (over the brand).
#   "Clock Rect Clear"          the clock on the left end with a chrome rect at x 300.
# The layout dump (no window) checks the compiled strip; the editor checks what it shows.
#   V1 — A chrome rect never overlaps the widget nearer its end: it is moved just past it.
#        Overlap Left: clock 168-308 (not 100); Overlap Right: clock 972-1112 (not 1050);
#        Clear: the clock keeps x 300. The zones start at the widgets' inner edge.
#   V2 — Wide Widgets compiles (report valid, no errors) with the warning "The brand and
#        clock are wider than the strip (300 of 280 px)."; the clock item is at 160.
#   V3 — Ticker Brand Clock Fixture: while the strip's right edge is dragged, the strip is
#        not recompiled and the brand and clock stay where its compile put them.
#   V4 — After the drop the clock sits at the new right edge, the brand at the left.
#   V5 — Wide Widgets in the editor: the status line says "The brand and clock are wider
#        than the strip (300 of 280 px)."; the clock is cut at the strip's end (160-280).
#   V6 — Clock Rect Overlap Left in the editor: the clock is drawn right after the brand.
#
# Reads the layout dump, the zone-rect, chrome-rect, strip-size and status-note test
# traces; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "strip_widget_items"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$WM_COMMAND       = 0x0111
$CMD_PROFILE_BASE = 100   # editor_chrome.h: layout i is command 100 + i
$VK_OEM_6         = 0xDD  # ']' selects the next rect; the first press selects the strip
$DRAG_PX          = 80    # how far the strip's right edge is dragged, screen pixels
$NEAR_PX          = 1     # rounding between canvas and screen pixels
$WIDE_NOTE        = "The brand and clock are wider than the strip (300 of 280 px)."

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
$zones = '"zones": [ { "role": "headlines", "id": "headlines" } ], "profile_layout": { "type": "row", "children": [ { "zone": "headlines", "flex": 1 } ] }'
function Add-Layout([string]$file, [string]$body) {
    Set-Content (Join-Path $tmp "profiles\$file") "{ $body, $zones }" -NoNewline
}
Add-Layout "strip-wide-widgets.json" '"name": "Wide Widgets", "container_width": 280, "container_height": 48, "brand": { "width": 160 }, "clock": { "width": 140 }'
Add-Layout "strip-rect-overlap-left.json" '"name": "Clock Rect Overlap Left", "container_width": 1280, "container_height": 48, "brand": { "width": 168 }, "clock_chrome": { "side": "left" }, "chrome": { "clock": { "x": 100, "y": 0, "width": 140, "height": 48 } }'
Add-Layout "strip-rect-overlap-right.json" '"name": "Clock Rect Overlap Right", "container_width": 1280, "container_height": 48, "brand": { "width": 168 }, "brand_chrome": { "side": "right" }, "chrome": { "clock": { "x": 1050, "y": 0, "width": 140, "height": 48 } }'
Add-Layout "strip-rect-clear.json" '"name": "Clock Rect Clear", "container_width": 1280, "container_height": 48, "brand": { "width": 168 }, "clock_chrome": { "side": "left" }, "chrome": { "clock": { "x": 300, "y": 0, "width": 140, "height": 48 } }'

# Layout index = place in the sorted file list (config_parse: ordinal sort, _template.json skipped).
$files = [string[]]@(Get-ChildItem (Join-Path $tmp "profiles") -Filter "*.json" | ForEach-Object { $_.Name } |
                     Where-Object { $_ -ne "_template.json" })
[Array]::Sort($files, [StringComparer]::Ordinal)
function Layout-Cmd([string]$file) {
    $i = [Array]::IndexOf($files, $file)
    if ($i -lt 0) { throw "INFRA -- no layout file $file" }
    return [IntPtr]($CMD_PROFILE_BASE + $i)
}

$savedDataDir = $env:GLAZELINE_DATA_DIR
try {
    $env:GLAZELINE_DATA_DIR = $tmp
    $exe = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
    # The layout dump at a strip width: one text file per layout.
    function Dump-At([int]$w) {
        $dir = Join-Path $PSScriptRoot "_runs\${scenarioName}_dump_$w"
        if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
        New-Item -ItemType Directory $dir -Force | Out-Null
        $env:GLAZELINE_LAYOUT_DUMP_DIR = $dir; $env:GLAZELINE_LAYOUT_DUMP_W = "$w"; $env:GLAZELINE_LAYOUT_DUMP_H = "48"
        try { & $exe | Out-Null } finally {
            Remove-Item env:GLAZELINE_LAYOUT_DUMP_DIR, env:GLAZELINE_LAYOUT_DUMP_W, env:GLAZELINE_LAYOUT_DUMP_H -ErrorAction SilentlyContinue
        }
        if ($LASTEXITCODE -ne 0) { throw "INFRA -- layout dump exited $LASTEXITCODE" }
        return $dir
    }
    function Dump-Has([string]$dir, [string]$name, [string[]]$lines) {
        # Each wanted line is a whole dump line or the end of one (debug lines start "debug N:").
        $text = @(Get-Content (Join-Path $dir ($name.Replace(' ', '_') + ".txt")))
        $missing = @()
        foreach ($l in $lines) { if (-not ($text | Where-Object { $_.EndsWith($l) })) { $missing += $l } }
        return $missing
    }

    # V1
    $d = Dump-At 1280
    $miss = @()
    $miss += Dump-Has $d "Clock Rect Overlap Left"  @("widget=brand outer=0,0,168,48", "widget=clock outer=168,0,140,48", "zone headlines: x=308 y=0 w=972 h=48")
    $miss += Dump-Has $d "Clock Rect Overlap Right" @("widget=clock outer=972,0,140,48", "widget=brand outer=1112,0,168,48", "zone headlines: x=0 y=0 w=972 h=48")
    $miss += Dump-Has $d "Clock Rect Clear"         @("widget=brand outer=0,0,168,48", "widget=clock outer=300,0,140,48", "zone headlines: x=440 y=0 w=840 h=48")
    $results += Report ($miss.Count -eq 0) ("V1: chrome rects over the other widget are moved past it; a clear one keeps its x" +
                                            $(if ($miss.Count) { "; missing: " + ($miss -join " | ") } else { "" }))

    # V2
    $d = Dump-At 280
    $miss = Dump-Has $d "Wide Widgets" @("mode: layout", "warning 0: $WIDE_NOTE", "widget=brand outer=0,0,160,48", "widget=clock outer=160,0,140,48")
    $report = Get-Content (Join-Path $d "Wide_Widgets.txt") | Where-Object { $_ -like "report:*" } | Select-Object -First 1
    $valid = $report -like "report: valid errors=0 *"
    $results += Report (($miss.Count -eq 0) -and $valid) ("V2: Wide Widgets: $report" +
                                                          $(if ($miss.Count) { "; missing: " + ($miss -join " | ") } else { "" }))

    # The editor.
    $ctx = Boot-Editor -ProfileName "Ticker Brand Clock Fixture" -TracePath $tracePath -WindowW 1920 -WindowH 900 -DataDir $tmp
    try {
        function Last-Match([string]$pat) {
            $m = Select-String -Path $tracePath -Pattern $pat | Select-Object -Last 1
            if (-not $m) { return $null }
            return $m.Matches[0].Groups
        }
        function Get-Chrome([string]$which) {
            $g = Last-Match "chrome-rect which=$which stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
            if (-not $g) { return $null }
            return @{ X = [int]$g[1].Value; W = [int]$g[3].Value }
        }
        function Get-Root {
            $g = Last-Match 'zone-rect idx=0 zone="" parent=-1 .* x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
            return @{ X = [int]$g[1].Value; Y = [int]$g[2].Value; W = [int]$g[3].Value; H = [int]$g[4].Value }
        }
        function Get-StripW { return [int](Last-Match 'strip-size w=(\d+) h=(\d+)')[1].Value }
        function Get-Zoom   { return [double](Last-Match 'strip-size .* zoom=([\d.]+)')[1].Value }
        function Near($a, $b) { return [Math]::Abs($a - $b) -le $NEAR_PX }

        # V3, V4
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]$VK_OEM_6, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $root0 = Get-Root; $w0 = Get-StripW; $brand0 = Get-Chrome "brand"; $clock0 = Get-Chrome "clock"
        $hx = $root0.X + $root0.W; $hy = $root0.Y + [int]($root0.H / 2)
        $linesBefore = @(Get-Content $tracePath).Count
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_LBUTTONDOWN, [IntPtr]$MK_LBUTTON, (MakeLParam $hx $hy)) | Out-Null
        Start-Sleep -Milliseconds 60   # input pacing: press, then move
        for ($i = 1; $i -le 4; ++$i) {
            [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]$MK_LBUTTON, (MakeLParam ($hx + [int]($DRAG_PX * $i / 4)) $hy)) | Out-Null
            Start-Sleep -Milliseconds 60   # input pacing: the pointer's speed
        }
        Sync-Editor -Hwnd $ctx.Hwnd
        $during = @(Get-Content $tracePath | Select-Object -Skip $linesBefore)
        $movedWidget = @($during | Where-Object { $_ -match 'chrome-rect which=(brand|clock)' -and $_ -notmatch "x=$($brand0.X) .*w=$($brand0.W) " -and $_ -notmatch "x=$($clock0.X) .*w=$($clock0.W) " })
        $wDuring = Get-StripW; $brandD = Get-Chrome "brand"; $clockD = Get-Chrome "clock"
        $ok3 = ($wDuring -eq $w0) -and ($movedWidget.Count -eq 0) -and ($brandD.X -eq $brand0.X) -and ($clockD.X -eq $clock0.X) -and
               (Near ($clock0.X + $clock0.W) ($root0.X + $root0.W))
        $results += Report $ok3 ("V3: during the drag: strip {0} (was {1}); brand x {2} w {3}; clock x {4} w {5}; strip right edge {6}" -f `
            $wDuring, $w0, $brandD.X, $brandD.W, $clockD.X, $clockD.W, ($root0.X + $root0.W))
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_LBUTTONUP, [IntPtr]0, (MakeLParam ($hx + $DRAG_PX) $hy)) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $root1 = Get-Root; $w1 = Get-StripW; $brand1 = Get-Chrome "brand"; $clock1 = Get-Chrome "clock"
        $ok4 = ($w1 -gt $w0) -and (Near $brand1.X $root1.X) -and (Near ($clock1.X + $clock1.W) ($root1.X + $root1.W)) -and
               (Near $clock1.W $clock0.W)
        $results += Report $ok4 ("V4: after the drop: strip {0}; brand x {1}; clock {2}-{3}; strip {4}-{5}" -f `
            $w1, $brand1.X, $clock1.X, ($clock1.X + $clock1.W), $root1.X, ($root1.X + $root1.W))

        # V5
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, (Layout-Cmd "strip-wide-widgets.json"), [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $note = Last-Match 'status-note text="([^"]*)"'
        $root = Get-Root; $s = Get-Zoom; $brand = Get-Chrome "brand"; $clock = Get-Chrome "clock"
        $ok5 = ($null -ne $note) -and ($note[1].Value -eq $WIDE_NOTE) -and ((Get-StripW) -eq 280) -and
               (Near $brand.W (160 * $s)) -and (Near $clock.X ($root.X + 160 * $s)) -and (Near $clock.W (120 * $s))
        $results += Report $ok5 ("V5: Wide Widgets: note `"{0}`"; brand w {1}; clock x {2} w {3} (strip x {4}, zoom {5})" -f `
            $(if ($note) { $note[1].Value } else { "" }), $brand.W, $clock.X, $clock.W, $root.X, $s)

        # V6
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, (Layout-Cmd "strip-rect-overlap-left.json"), [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $root = Get-Root; $s = Get-Zoom; $brand = Get-Chrome "brand"; $clock = Get-Chrome "clock"
        $ok6 = (Near $brand.X $root.X) -and (Near $clock.X ($brand.X + $brand.W)) -and (Near $clock.X ($root.X + 168 * $s))
        $results += Report $ok6 ("V6: Clock Rect Overlap Left: brand x {0} w {1}; clock x {2} (file x 100 would be {3})" -f `
            $brand.X, $brand.W, $clock.X, [int]($root.X + 100 * $s))
    }
    finally { Stop-Editor -Ctx $ctx }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
