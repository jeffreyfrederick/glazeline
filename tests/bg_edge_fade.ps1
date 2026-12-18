# ──────────────────────────────────────────────────────────────────────
# bg_edge_fade.ps1 -- Edge fade on the brand's and clock's own background
# (effects.regions.<brand|clock>.background.fade {edge, width}).
#
# Part 1, the editor, on a copy of assets ("Ticker", -AutoFit -NoOverlay):
#   E1 = the clock's Background card, once on, shows Edge fade Off / Left / Right / Both
#   E2 = Both, then the quick width 16, then Save: clock.background.fade {both, 16}
#   E3 = typing 12 in its Width, Enter, Save: width 12
#   E4 = the brand: Background on, Right (no width yet: the default 24), Save: {right, 24}
#   E5 = the brand's Off, Save: the brand's background has no "fade" (off is never written)
#   E6 = one Undo, Save: {right, 24} again
#   E7 = the clock's Off writes no fade; a width chosen while Off turns it on toward the content
#        (the clock at the right end: left)
# Part 2, the strip, on hand-written layouts in a second copy: 1280 x 48, brand 168 on the
# left, clock 140 on the right, both on a solid blue background, one empty zone between on
# solid grey with its background running under the clock, and colors.json column.background
# (the strip under the brand) the same grey. No overlay, shadow or fade on the widgets.
#   P1 = across each faded edge, every column of the background band (rows above and below
#        the text) is blue mixed into grey by 1 - smoothstep, from whole at `width` in from
#        the edge to nothing at it, within FORMULA_LEVELS on each channel
#   P2 = no step: neighboring columns differ by at most the curve's steepest change plus
#        STEP_SLACK levels
#   P3 = the edge column is the strip's grey, within EDGE_LEVELS (the fade ends at nothing)
#   P4 = the text is unchanged: every pixel that is white text (red and green >= TEXT_WHITE)
#        with no fade is still white with the fade (the clock: only when the time shown is
#        the same in both pictures; else that case is shot again)
#   P5 = the unfaded edges and the middle stay solid blue
# PNGs and traces go to tests\_runs\bg_edge_fade\.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
Add-Type -AssemblyName System.Drawing

$scenarioName = "bg_edge_fade"
$runDir  = Join-Path $PSScriptRoot "_runs\$scenarioName"
New-Item -ItemType Directory -Force $runDir | Out-Null
$results = @()

$WM_COMMAND = 0x0111
$CMD_SAVE   = 9
$CMD_UNDO   = 12
$CMD_TOGGLE_GRID = 10
$CMD_TOGGLE_GAPS = 11
$VK_RETURN  = 0x0D
$VK_BACK    = 0x08
$POINTER_AWAY = @{ X = 8; Y = 560 }   # client point well below the strip (window 600 tall)
$PANEL_BOTTOM = 920                   # lowest panel row clicked (window 1000 tall), else scroll

$STRIP_W = 1280; $STRIP_H = 48; $BRAND_W = 168; $CLOCK_W = 140
$BLUE  = @(0x00, 0x50, 0xFF); $BLUE_HEX = "#0050FF"
$GREY  = @(0x80, 0x80, 0x80); $GREY_HEX = "#808080"
# Background band: rows 2..5 from the top and bottom (text is centered and never reaches them).
$EDGE_SKIP = 2; $BAND_ROWS = 4
# 17 straight pieces of a smoothstep, 8-bit rounding and ClearType-free fills: a few levels.
$FORMULA_LEVELS = 4
$STEP_SLACK     = 3
$EDGE_LEVELS    = 3
$SOLID_LEVELS   = 2
$TEXT_WHITE     = 250
$TEXT_MIN_PX    = 40    # a widget's text has at least this many white pixels
$LAYOUT_WAIT_TRIES = 60; $LAYOUT_WAIT_STEP_MS = 50

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Click-Rect($ctx, $r) {
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd | Out-Null
}
function Get-Chrome([string]$trace, [string]$which) {
    $m = $null
    foreach ($l in Get-Content $trace) {
        if ($l -match "chrome-rect which=$which stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)") { $m = $Matches.Clone() }
    }
    if ($null -eq $m) { return $null }
    return @{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
}
function Get-QuickPill([string]$trace, [string]$label) {
    $pat = '\[editor\] quickbar-rect label="' + [regex]::Escape($label) + '" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $m = $null
    foreach ($line in Get-Content $trace) { if ($line -match $pat) { $m = $Matches.Clone() } }
    if ($null -eq $m) { return $null }
    return @{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
}
function Save($ctx) {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd | Out-Null
}
# A segment in the panel, scrolled into view first (the Background card sits low).
function Get-Seg($ctx, [string]$trace, [string]$field, [string]$choice, [string]$zone) {
    $r = Get-SegmentRect -TracePath $trace -FieldId $field -Choice $choice -Zone $zone
    for ($i = 0; $i -lt 10 -and $null -ne $r -and $r.Y + $r.H -gt $PANEL_BOTTOM; ++$i) {
        Scroll-Wheel -Hwnd $ctx.Hwnd -X ($r.X + 4) -Y 400 -Notches -2
        Sync-Editor -Hwnd $ctx.Hwnd | Out-Null
        $r = Get-SegmentRect -TracePath $trace -FieldId $field -Choice $choice -Zone $zone
    }
    return $r
}
function Read-Fade([string]$path, [string]$which) {
    $j = [IO.File]::ReadAllText($path) | ConvertFrom-Json
    $bg = $j.effects.regions.$which.background
    if ($null -eq $bg) { return "no background" }
    if ($null -eq $bg.fade) { return "no fade" }
    return "$($bg.fade.edge) $($bg.fade.width)"
}

# ─── Part 1: the editor ────────────────────────────────────────────────
$data = New-AssetsCopy -Name "${scenarioName}_ui"
Set-Content (Join-Path $data "settings.json") '{"profile":"Ticker"}' -NoNewline
$profilePath = Join-Path $data "profiles\ticker.json"
$trace = Join-Path $runDir "ui.log"
$savedDataDir = $env:GLAZELINE_DATA_DIR
$ctx = Boot-Editor -ProfileName "Ticker" -TracePath $trace -WindowW 1920 -WindowH 1000 -AutoFit -NoOverlay -DataDir $data
try {
    $k = $null
    for ($i = 0; $i -lt 40 -and $null -eq $k; ++$i) { Start-Sleep -Milliseconds 100; $k = Get-Chrome $trace "clock" }
    if ($null -eq $k) { throw "INFRA -- no clock on the strip" }
    Click-Rect $ctx $k
    Click-Rect $ctx (Get-QuickPill $trace "Colors")
    $sw = Get-FieldRect -TracePath $trace -FieldId "BackgroundEnabled" -Zone "clock"
    if ($null -eq $sw) { throw "INFRA -- no clock Background switch" }
    Click-Rect $ctx $sw

    # E1
    $have = @("Off", "Left", "Right", "Both") | Where-Object { $null -ne (Get-SegmentRect -TracePath $trace -FieldId "BgFadeEdge" -Choice $_ -Zone "clock") }
    $results += Report (@($have).Count -eq 4) ("E1: clock Edge fade choices '{0}'" -f ($have -join ","))
    $offChosen = Get-SegmentRect -TracePath $trace -FieldId "BgFadeEdge" -Choice "Off" -Zone "clock"
    $results += Report ($null -ne $offChosen -and $offChosen.Chosen -eq 1) "E1b: Off is chosen at first"

    # E2
    $both = Get-Seg $ctx $trace "BgFadeEdge" "Both" "clock"
    if ($null -ne $both) { Click-Rect $ctx $both }
    $q16 = Get-Seg $ctx $trace "BgFadeWidthQuick" "16" "clock"
    if ($null -ne $q16) { Click-Rect $ctx $q16 }
    Save $ctx
    $f = Read-Fade $profilePath "clock"
    $results += Report ($f -eq "both 16") "E2: clock.background.fade after Both and 16: '$f'"

    # E3
    $wf = Get-FieldRect -TracePath $trace -FieldId "BgFadeWidth" -Zone "clock"
    if ($null -ne $wf) {
        Click-Rect $ctx $wf
        for ($i = 0; $i -lt 6; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
        Type-Text -Hwnd $ctx.Hwnd -Text "12"
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
        Sync-Editor -Hwnd $ctx.Hwnd | Out-Null
    }
    Save $ctx
    $f = Read-Fade $profilePath "clock"
    $results += Report ($f -eq "both 12") "E3: after typing 12: '$f'"

    # E4
    $b = Get-Chrome $trace "brand"
    Click-Rect $ctx $b
    Click-Rect $ctx (Get-QuickPill $trace "Colors")
    $bsw = Get-FieldRect -TracePath $trace -FieldId "BackgroundEnabled" -Zone "brand"
    if ($null -ne $bsw) { Click-Rect $ctx $bsw }
    $right = Get-Seg $ctx $trace "BgFadeEdge" "Right" "brand"
    if ($null -ne $right) { Click-Rect $ctx $right }
    Save $ctx
    $f = Read-Fade $profilePath "brand"
    $results += Report ($f -eq "right 24") "E4: brand.background.fade after Right: '$f'"

    # E5
    $off = Get-Seg $ctx $trace "BgFadeEdge" "Off" "brand"
    if ($null -ne $off) { Click-Rect $ctx $off }
    Save $ctx
    $f = Read-Fade $profilePath "brand"
    $results += Report ($f -eq "no fade") "E5: after Off: '$f'"

    # E6
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd | Out-Null
    Save $ctx
    $f = Read-Fade $profilePath "brand"
    $results += Report ($f -eq "right 24") "E6: after one Undo: '$f'"

    # E7: the clock back to Off, then the quick width 8: on, toward the content (the clock sits
    # at the right end, so its left edge).
    Click-Rect $ctx $k
    $coff = Get-Seg $ctx $trace "BgFadeEdge" "Off" "clock"
    if ($null -ne $coff) { Click-Rect $ctx $coff }
    Save $ctx
    $f0 = Read-Fade $profilePath "clock"
    $q8 = Get-Seg $ctx $trace "BgFadeWidthQuick" "8" "clock"
    if ($null -ne $q8) { Click-Rect $ctx $q8 }
    Save $ctx
    $f = Read-Fade $profilePath "clock"
    $results += Report (($f0 -eq "no fade") -and ($f -eq "left 8")) "E7: Off: '$f0'; then 8: '$f'"
}
finally {
    Stop-Editor -Ctx $ctx
    $env:GLAZELINE_DATA_DIR = $savedDataDir
}

# ─── Part 2: the strip ─────────────────────────────────────────────────
$pdata = New-AssetsCopy -Name "${scenarioName}_px"
$colorsPath = Join-Path $pdata "colors.json"
$colors = [IO.File]::ReadAllText($colorsPath)
# A two-stop gradient: a solid column.background leaves the strip's base brush unmade.
$colors = [regex]::Replace($colors, '("column"\s*:\s*\{\s*"background"\s*:\s*)"[^"]*"', ('$1"linear(180,' + $GREY_HEX + ' 0%,' + $GREY_HEX + ' 100%)"'), 1)
[IO.File]::WriteAllText($colorsPath, $colors, (New-Object System.Text.UTF8Encoding $false))
Get-ChildItem (Join-Path $pdata "profiles") -Filter *.json | Where-Object { $_.Name -ne "_template.json" } | Remove-Item

function Write-Layout([string]$file, [string]$name, [string]$brandFade, [string]$clockFade) {
    $bf = $(if ($brandFade) { ", `"fade`": $brandFade" } else { "" })
    $cf = $(if ($clockFade) { ", `"fade`": $clockFade" } else { "" })
    $json = @"
{
  "format": 2,
  "name": "$name",
  "strip": {
    "width": $STRIP_W,
    "height": $STRIP_H,
    "direction": "across",
    "items": [
      { "widget": "brand", "width": $BRAND_W, "padding": { "left": 12, "right": 12 } },
      { "zone": "bgf_zone" },
      { "widget": "clock", "width": $CLOCK_W, "hours": 24, "seconds": false }
    ]
  },
  "zones": [ { "role": "bgf_zone", "id": "bgf_zone", "render": { "mode": "seamless", "edges": ["left", "right"] } } ],
  "effects": { "regions": {
    "bgf_zone": { "background": { "enabled": true, "gradient": "$GREY_HEX" } },
    "brand": { "background": { "enabled": true, "gradient": "$BLUE_HEX"$bf },
               "shadow": { "enabled": false, "width": 0 }, "fade": { "enabled": false, "width": 0 } },
    "clock": { "background": { "enabled": true, "gradient": "$BLUE_HEX"$cf },
               "shadow": { "enabled": false, "width": 0 }, "fade": { "enabled": false, "width": 0 } }
  } },
  "animation_overrides": {}
}
"@
    Set-Content (Join-Path $pdata "profiles\$file") $json -NoNewline
}
$cases = @(
    @{ Name = "BgFade Off";   File = "bgf-off.json";   B = $null;                         K = $null }
    @{ Name = "BgFade Inner"; File = "bgf-inner.json"; B = @{ E = "right"; W = 24 };      K = @{ E = "left";  W = 24 } }
    @{ Name = "BgFade Outer"; File = "bgf-outer.json"; B = @{ E = "left";  W = 16 };      K = @{ E = "right"; W = 16 } }
    @{ Name = "BgFade Both";  File = "bgf-both.json";  B = @{ E = "both";  W = 24 };      K = @{ E = "both";  W = 32 } }
)
foreach ($c in $cases) {
    $bj = $(if ($c.B) { "{ `"edge`": `"$($c.B.E)`", `"width`": $($c.B.W) }" } else { "" })
    $kj = $(if ($c.K) { "{ `"edge`": `"$($c.K.E)`", `"width`": $($c.K.W) }" } else { "" })
    Write-Layout $c.File $c.Name $bj $kj
}

# RGB of every pixel: @{ W; H; P = byte[] BGRA; S = stride }.
function Read-Img([string]$path) {
    $bmp = [System.Drawing.Bitmap]::new($path)
    try {
        $rect = [System.Drawing.Rectangle]::new(0, 0, $bmp.Width, $bmp.Height)
        $d = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
        try { $bytes = New-Object byte[] ($d.Stride * $bmp.Height); [System.Runtime.InteropServices.Marshal]::Copy($d.Scan0, $bytes, 0, $bytes.Length); $s = $d.Stride }
        finally { $bmp.UnlockBits($d) }
        return @{ W = $bmp.Width; H = $bmp.Height; P = $bytes; S = $s }
    } finally { $bmp.Dispose() }
}
function Px($img, [int]$x, [int]$y) { $o = $y * $img.S + 4 * $x; return @($img.P[$o + 2], $img.P[$o + 1], $img.P[$o]) }
# Mean RGB of column x over the background band rows.
function Band($img, [int]$x) {
    $rows = @(($EDGE_SKIP)..($EDGE_SKIP + $BAND_ROWS - 1)) + @(($img.H - $EDGE_SKIP - $BAND_ROWS)..($img.H - $EDGE_SKIP - 1))
    $s = @(0.0, 0.0, 0.0)
    foreach ($y in $rows) { $p = Px $img $x $y; for ($ch = 0; $ch -lt 3; ++$ch) { $s[$ch] += $p[$ch] } }
    return @(($s[0] / $rows.Count), ($s[1] / $rows.Count), ($s[2] / $rows.Count))
}
function Smoothstep([double]$t) { $t = [Math]::Min(1.0, [Math]::Max(0.0, $t)); return $t * $t * (3.0 - 2.0 * $t) }
function MaxCh($a, $b) { $m = 0.0; for ($ch = 0; $ch -lt 3; ++$ch) { $m = [Math]::Max($m, [Math]::Abs($a[$ch] - $b[$ch])) }; return $m }

# P1-P3 for one faded edge. $edgeX: the strip column boundary at the edge; $dir -1 when the
# fade runs toward a right edge (columns edgeX-1, edgeX-2, ...), +1 toward a left edge.
function Test-Edge([string]$label, $img, [int]$edgeX, [int]$dir, [double]$w) {
    $worst = 0.0; $worstX = -1; $steep = 0.0; $prev = $null
    for ($i = [int]$w + 2; $i -ge 0; --$i) {
        $x = $(if ($dir -gt 0) { $edgeX + $i } else { $edgeX - 1 - $i })
        $a = 1.0 - (Smoothstep ((([double]$w) - ($i + 0.5)) / $w))   # i = columns from the edge
        $want = @(0..2 | ForEach-Object { $GREY[$_] + ($BLUE[$_] - $GREY[$_]) * $a })
        $got = Band $img $x
        $d = MaxCh $got $want
        if ($d -gt $worst) { $worst = $d; $worstX = $x }
        if ($null -ne $prev) { $steep = [Math]::Max($steep, (MaxCh $got $prev)) }
        $prev = $got
    }
    $maxSlope = 0.0; for ($ch = 0; $ch -lt 3; ++$ch) { $maxSlope = [Math]::Max($maxSlope, 1.5 * [Math]::Abs($BLUE[$ch] - $GREY[$ch]) / $w) }
    $edgeCol = $(if ($dir -gt 0) { $edgeX } else { $edgeX - 1 })
    $edgeD = MaxCh (Band $img $edgeCol) $GREY
    $out = @()
    $out += Report ($worst -le $FORMULA_LEVELS) ("{0} P1: eased over {1} px, worst {2:N1} at x {3} (<= {4})" -f $label, $w, $worst, $worstX, $FORMULA_LEVELS)
    $out += Report ($steep -le [Math]::Ceiling($maxSlope) + $STEP_SLACK) ("{0} P2: largest step {1:N1} (<= {2})" -f $label, $steep, ([Math]::Ceiling($maxSlope) + $STEP_SLACK))
    $out += Report ($edgeD -le $EDGE_LEVELS) ("{0} P3: edge column x {1} is grey within {2:N1} (<= {3})" -f $label, $edgeCol, $edgeD, $EDGE_LEVELS)
    return $out
}
function Test-Solid([string]$label, $img, [int]$x) {
    $d = MaxCh (Band $img $x) $BLUE
    return Report ($d -le $SOLID_LEVELS) ("{0} P5: x {1} solid blue within {2:N1}" -f $label, $x, $d)
}
# White text pixels inside [x0, x1) over the middle rows, by red and green: the blue background
# already has blue at 255, so a text edge's blue only shows against the fade's grey (ClearType
# blends each channel on its own). Red and green are higher over grey than over blue, so a
# pixel white in both with no fade stays so with one unless the text itself got fainter.
function White-Set($img, [int]$x0, [int]$x1) {
    $set = New-Object System.Collections.Generic.HashSet[int]
    for ($y = $EDGE_SKIP + $BAND_ROWS; $y -lt $img.H - $EDGE_SKIP - $BAND_ROWS; ++$y) {
        for ($x = $x0; $x -lt $x1; ++$x) {
            $p = Px $img $x $y
            if ($p[0] -ge $TEXT_WHITE -and $p[1] -ge $TEXT_WHITE) { [void]$set.Add($y * 4096 + $x) }
        }
    }
    return ,$set
}

function Shoot($c) {
    $slug = ($c.Name -replace '[^A-Za-z0-9]+', '_').Trim('_')
    $tp = Join-Path $runDir "$slug.log"
    Set-Content (Join-Path $pdata "settings.json") "{`"profile`":`"$($c.Name)`"}" -NoNewline
    $cx = Boot-Editor -ProfileName $c.Name -TracePath $tp -WindowW 1920 -WindowH 600 -NoOverlay -DataDir $pdata
    try {
        $lay = $null
        for ($t = 0; $t -lt $LAYOUT_WAIT_TRIES; ++$t) {
            Start-Sleep -Milliseconds $LAYOUT_WAIT_STEP_MS
            $lay = Get-StripLayout -TracePath $tp
            if ($lay -and $lay.Zones.Count -gt 0 -and $lay.Brand -and $lay.Clock) { break }
        }
        $root = $(if ($lay) { $lay.Zones | Where-Object { $_.Idx -eq 0 } | Select-Object -First 1 })
        if ($null -eq $root -or $null -eq $lay.Brand -or $null -eq $lay.Clock) { throw "INFRA -- $($c.Name): no strip / brand / clock in the trace" }
        $strip = @{ X = $root.X; Y = $root.Y; W = $root.W; H = $root.H }
        [SmokeP]::PostMessageW($cx.Hwnd, 0x0200, [IntPtr]0, (MakeLParam $POINTER_AWAY.X $POINTER_AWAY.Y)) | Out-Null
        foreach ($cmd in @($CMD_TOGGLE_GRID, $CMD_TOGGLE_GAPS)) { [SmokeP]::PostMessageW($cx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null }
        Sync-Editor -Hwnd $cx.Hwnd | Out-Null
        Start-Sleep -Milliseconds 300
        $png = Join-Path $runDir "$slug.png"
        Capture-Rect -Hwnd $cx.Hwnd -Rect $strip -OutPath $png | Out-Null
        $time = $null
        foreach ($l in Get-Content $tp) { if ($l -match '\[glazeline\] clock-text text="([^"]*)"') { $time = $Matches[1] } }
        return @{ Img = (Read-Img $png); Time = $time
                  BL = $lay.Brand.X - $strip.X; KL = $lay.Clock.X - $strip.X; BW = $lay.Brand.W; KW = $lay.Clock.W }
    } finally { Stop-Editor -Ctx $cx }
}

$env:GLAZELINE_COLORS_PATH = $colorsPath
try {
    $ref = Shoot $cases[0]
    $bR = $ref.BL + $ref.BW; $kL = $ref.KL; $kR = $ref.KL + $ref.KW
    $refBrandText = White-Set $ref.Img $ref.BL $bR
    $refClockText = White-Set $ref.Img $kL $kR
    $results += Report ($refBrandText.Count -ge $TEXT_MIN_PX -and $refClockText.Count -ge $TEXT_MIN_PX) `
        ("reference: white text pixels brand {0}, clock {1} (>= {2})" -f $refBrandText.Count, $refClockText.Count, $TEXT_MIN_PX)
    foreach ($c in $cases[1..($cases.Count - 1)]) {
        Write-Host "-- $($c.Name)"
        $s = Shoot $c
        if ($s.Time -ne $ref.Time) {   # the minute turned between the two pictures
            $ref = Shoot $cases[0]; $refClockText = White-Set $ref.Img $kL $kR
            if ($s.Time -ne $ref.Time) { $s = Shoot $c }
        }
        $img = $s.Img
        foreach ($wd in @(@{ N = "brand"; F = $c.B; L = $ref.BL; R = $bR }, @{ N = "clock"; F = $c.K; L = $kL; R = $kR })) {
            $tag = "{0} {1}" -f $c.Name, $wd.N
            $e = $wd.F.E; $w = [double]$wd.F.W
            if ($e -ne "right") { $results += Test-Edge "$tag left"  $img $wd.L 1  $w } else { $results += Test-Solid "$tag left"  $img $wd.L }
            if ($e -ne "left")  { $results += Test-Edge "$tag right" $img $wd.R -1 $w } else { $results += Test-Solid "$tag right" $img ($wd.R - 1) }
            $results += Test-Solid "$tag middle" $img ([int](($wd.L + $wd.R) / 2))
        }
        # P4
        $bNow = White-Set $img $ref.BL $bR
        $lostB = 0; foreach ($p in $refBrandText) { if (-not $bNow.Contains($p)) { ++$lostB } }
        $results += Report ($lostB -eq 0) ("{0} P4: brand text: {1} of {2} white pixels lost" -f $c.Name, $lostB, $refBrandText.Count)
        if ($s.Time -eq $ref.Time) {
            $kNow = White-Set $img $kL $kR
            $lostK = 0; foreach ($p in $refClockText) { if (-not $kNow.Contains($p)) { ++$lostK } }
            $results += Report ($lostK -eq 0) ("{0} P4: clock text '{1}': {2} of {3} white pixels lost" -f $c.Name, $s.Time, $lostK, $refClockText.Count)
        } else {
            $results += Report $false ("{0} P4: the clock's time kept changing between pictures ('{1}' vs '{2}')" -f $c.Name, $s.Time, $ref.Time)
        }
    }
}
finally {
    Remove-Item env:GLAZELINE_COLORS_PATH -ErrorAction SilentlyContinue
    $env:GLAZELINE_DATA_DIR = $savedDataDir
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
exit 1
