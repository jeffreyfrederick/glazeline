# ──────────────────────────────────────────────────────────────────────
# layout_text_color.ps1 -- the brand's and the clock's text color belong to each layout
# (brand.color / clock.color on the strip's widget items); a layout without them uses
# colors.json's.
#
# Works on a copy of assets (tests\_runs\layout_text_color_data), never the shipped files.
# The copy's colors.json gets light green brand text and magenta clock text, so the fallback
# is told apart from white and from the colors picked here. Layouts:
#   ticker.json        "Ticker"      (A) the shipped Ticker, edited here
#   ticker-copy.json   "Ticker Copy" (B) the same strip under another name, never edited
#   old-ticker.json    "Old Ticker"  a format 1 layout with the brand and the clock
#   old-colored.json   "Old Colored" a format 1 layout with brand_chrome.color / clock_chrome.color
# Strip pixels are read in the brand's and the clock's text: the mean of the brightest pixels
# inside each panel.
#
#   T1 = untouched layouts save byte for byte (Save's writer, no window): no brand.color /
#        clock.color, and the format 1 layout's save has neither; a format 1 layout's
#        brand_chrome.color / clock_chrome.color are saved as the items' "color"
#   T2 = both Text cards say the color is for this layout
#   T3 = at start, Ticker shows the colors.json colors
#   T4 = Ticker: brand text -> #FFD700 and clock text -> #00E5FF in the editor; the strip shows
#        them; one undo step each
#   T5 = Save writes the keys on Ticker's brand and clock items; colors.json is unchanged
#   T6 = Ticker Copy shows the colors.json colors; Ticker again its own; Ticker Copy again
#        colors.json's; the format 1 layout colors.json's; their files are unchanged
#   T7 = back on Ticker, two Undos and Save: the file is the original byte for byte and the
#        strip shows the colors.json colors again
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
Add-Type -AssemblyName System.Drawing

$scenarioName = "layout_text_color"
$runDir    = Join-Path $PSScriptRoot "_runs\$scenarioName"
$tracePath = Join-Path $runDir "$scenarioName.log"
New-Item -ItemType Directory -Force $runDir | Out-Null
$results = @()

$WM_COMMAND = 0x0111; $WM_MOUSEMOVE = 0x0200
$CMD_SAVE = 9; $CMD_UNDO = 12
$CMD_PROFILE_BASE = 100   # editor_chrome.h: layout i is command 100 + i
$VK_RETURN = 0x0D; $VK_ESCAPE = 0x1B; $VK_BACK = 0x08
$PICKER_CLOSED   = '^\[picker\] closed which=color$'
$PICKER_CLOSE_MS = 5000

$SHARED_BRAND = "#80FF80"   # colors.json brand.color in the copy
$SHARED_CLOCK = "#FF80FF"   # colors.json clock.color in the copy
$PICK_BRAND   = "#FFD700"
$PICK_CLOCK   = "#00E5FF"
$INSET_PX     = 8      # keeps the selection outline and panel edges out of the sample
$TOP_PIXELS   = 24     # brightest pixels averaged: the glyphs' cores
$NEAR_LEVELS  = 70     # how close (per channel, 0..255) the text must be to the expected color
$POINTER_AWAY = @{ X = 960; Y = 900 }   # a canvas point well below the strip

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Count-Trace([string]$pattern) {
    return @(Get-Content $tracePath | Where-Object { $_ -match $pattern }).Count
}
function Post-Command([int]$cmd) {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Chrome-Rect([string]$which) {
    $r = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match "chrome-rect which=$which stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)") {
            $r = @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
        }
    }
    return $r
}
function Click-Rect($r) {
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}
# The latest rect of a field, even above the panel (negative y).
function Field-Rect([string]$field, [string]$zone) {
    $m = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match "field-rect field=$field profile=\d+ zone=`"$zone`" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)") { $m = $Matches.Clone() }
    }
    if ($null -eq $m) { return $null }
    return @{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
}
# Scrolls the panel until the field is on screen, then returns its rect.
function Visible-Field([string]$field, [string]$zone) {
    for ($i = 0; $i -lt 8; ++$i) {
        $r = Field-Rect $field $zone
        if ($null -eq $r) { Sync-Editor -Hwnd $ctx.Hwnd; continue }
        if ($r.Y -lt 60) { Scroll-Wheel -Hwnd $ctx.Hwnd -X ($r.X + 4) -Y 300 -Notches 2 }
        elseif ($r.Y + $r.H -gt $ctx.MainH - 120) { Scroll-Wheel -Hwnd $ctx.Hwnd -X ($r.X + 4) -Y 300 -Notches -2 }
        else { return $r }
        Sync-Editor -Hwnd $ctx.Hwnd
    }
    return (Field-Rect $field $zone)
}
# Selects the widget, opens its Text color well, types the hex and presses Enter.
function Pick-TextColor([string]$which, [string]$field, [string]$hex) {
    Click-Rect (Chrome-Rect $which)
    $well = Visible-Field $field $which
    if ($null -eq $well) { throw "INFRA -- no $field well" }
    Click-Rect $well
    $h = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match '\[picker\] hex-rect x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') {
            $h = @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
        }
    }
    if ($null -eq $h) { throw "INFRA -- no picker hex-rect" }
    Click-Rect $h
    for ($i = 0; $i -lt 10; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
    Type-Text -Hwnd $ctx.Hwnd -Text $hex
    $mark = Get-TraceMark $tracePath
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    $null = Wait-Trace -TracePath $tracePath -Pattern $PICKER_CLOSED -Since $mark -TimeoutMs $PICKER_CLOSE_MS
}
function Hex-Rgb([string]$hex) {
    $h = $hex.TrimStart('#')
    return @([Convert]::ToInt32($h.Substring(0, 2), 16), [Convert]::ToInt32($h.Substring(2, 2), 16),
             [Convert]::ToInt32($h.Substring(4, 2), 16))
}
# Mean R, G, B of the brightest pixels inside the widget's panel.
function Text-Color([string]$which, [string]$name) {
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE   # nothing selected: no outline or glow
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]0, (MakeLParam $POINTER_AWAY.X $POINTER_AWAY.Y)) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd | Out-Null
    Start-Sleep -Milliseconds 300
    $r = Chrome-Rect $which
    if ($null -eq $r -or $r.W -le 2 * $INSET_PX) { throw "INFRA -- no $which on the strip" }
    $inner = @{ X = $r.X + $INSET_PX; Y = $r.Y + 2; W = $r.W - 2 * $INSET_PX; H = $r.H - 4 }
    $png = Join-Path $runDir "$name.png"
    Capture-Rect -Hwnd $ctx.Hwnd -Rect $inner -OutPath $png | Out-Null
    $bmp = [System.Drawing.Bitmap]::new($png)
    try {
        $px = New-Object System.Collections.Generic.List[object]
        for ($y = 0; $y -lt $bmp.Height; ++$y) {
            for ($x = 0; $x -lt $bmp.Width; ++$x) {
                $c = $bmp.GetPixel($x, $y)
                $px.Add(@(($c.R + $c.G + $c.B), $c.R, $c.G, $c.B))
            }
        }
        $top = @($px | Sort-Object { $_[0] } -Descending | Select-Object -First $TOP_PIXELS)
        $sr = 0.0; $sg = 0.0; $sb = 0.0
        foreach ($p in $top) { $sr += $p[1]; $sg += $p[2]; $sb += $p[3] }
        return @(($sr / $top.Count), ($sg / $top.Count), ($sb / $top.Count))
    } finally { $bmp.Dispose() }
}
function Near($c, [string]$hex) {
    $e = Hex-Rgb $hex
    return ([Math]::Abs($c[0] - $e[0]) -le $NEAR_LEVELS) -and ([Math]::Abs($c[1] - $e[1]) -le $NEAR_LEVELS) -and
           ([Math]::Abs($c[2] - $e[2]) -le $NEAR_LEVELS)
}
function Fmt($c) { return "({0:N0},{1:N0},{2:N0})" -f $c[0], $c[1], $c[2] }
function Check-Colors([string]$tag, [string]$what, [string]$brandHex, [string]$clockHex) {
    $b = Text-Color "brand" "$tag-brand"
    $k = Text-Color "clock" "$tag-clock"
    $script:results += Report (Near $b $brandHex) ("${tag}a: $what brand text {0}, want {1}" -f (Fmt $b), $brandHex)
    $script:results += Report (Near $k $clockHex) ("${tag}b: $what clock text {0}, want {1}" -f (Fmt $k), $clockHex)
}
function Same-Bytes([byte[]]$a, [string]$path) {
    return [System.Linq.Enumerable]::SequenceEqual($a, [byte[]][IO.File]::ReadAllBytes($path))
}
# The brand or clock item of a saved layout's strip.
function Widget-Item($j, [string]$which) { return @($j.strip.items | Where-Object { $_.widget -eq $which })[0] }
function Has-Key($o, [string]$key) { return ($null -ne $o) -and ($o.PSObject.Properties.Name -contains $key) }

# ── The data copy ──
$data = New-AssetsCopy -Name $scenarioName
$colorsPath = Join-Path $data "colors.json"
$colors = [IO.File]::ReadAllText($colorsPath)
$colors = [regex]::Replace($colors, '("brand"\s*:\s*\{[^}]*?"color"\s*:\s*)"[^"]*"', ('$1"' + $SHARED_BRAND + '"'), 1)
$colors = [regex]::Replace($colors, '("clock"\s*:\s*\{[^}]*?"color"\s*:\s*)"[^"]*"', ('$1"' + $SHARED_CLOCK + '"'), 1)
$utf8 = New-Object System.Text.UTF8Encoding $false
[IO.File]::WriteAllText($colorsPath, $colors, $utf8)
$profiles = Join-Path $data "profiles"
$pathA   = Join-Path $profiles "ticker.json"
$pathB   = Join-Path $profiles "ticker-copy.json"
$pathOld = Join-Path $profiles "old-ticker.json"
[IO.File]::WriteAllText($pathB, ([IO.File]::ReadAllText($pathA) -replace '"name": "Ticker"', '"name": "Ticker Copy"'), $utf8)
[IO.File]::WriteAllText($pathOld, ('{ "name": "Old Ticker", "container_width": 1280, "container_height": 48, ' +
    '"brand": { "width": 168 }, "clock": { "width": 140 }, "zones": [ { "role": "headlines", "id": "headlines" } ], ' +
    '"profile_layout": { "type": "row", "children": [ { "zone": "headlines", "flex": 1 } ] } }'), $utf8)
$pathOldColored = Join-Path $profiles "old-colored.json"
[IO.File]::WriteAllText($pathOldColored, ('{ "name": "Old Colored", "container_width": 1280, "container_height": 48, ' +
    '"brand": { "width": 168 }, "clock": { "width": 140 }, "brand_chrome": { "color": "' + $PICK_BRAND + '" }, ' +
    '"clock_chrome": { "color": "' + $PICK_CLOCK + '" }, "zones": [ { "role": "headlines", "id": "headlines" } ], ' +
    '"profile_layout": { "type": "row", "children": [ { "zone": "headlines", "flex": 1 } ] } }'), $utf8)
$origA   = [IO.File]::ReadAllBytes($pathA)
$origB   = [IO.File]::ReadAllBytes($pathB)
$origOld = [IO.File]::ReadAllBytes($pathOld)
$origColors = [IO.File]::ReadAllBytes($colorsPath)

# Layout index = place in the sorted file list (config_parse: ordinal sort, _template.json skipped).
$files = [string[]]@(Get-ChildItem $profiles -Filter "*.json" | ForEach-Object { $_.Name } | Where-Object { $_ -ne "_template.json" })
[Array]::Sort($files, [StringComparer]::Ordinal)
function Layout-Cmd([string]$file) {
    $i = [Array]::IndexOf($files, $file)
    if ($i -lt 0) { throw "INFRA -- no layout file $file" }
    return $CMD_PROFILE_BASE + $i
}

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_COLORS_PATH = $colorsPath
try {
    # T1: Save's writer on the untouched layouts (no window).
    $resave = Join-Path $runDir "resave"
    if (Test-Path $resave) { Remove-Item $resave -Recurse -Force }
    $env:GLAZELINE_DATA_DIR = $data
    $env:GLAZELINE_RESAVE_DIR = $resave
    try { & (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path | Out-Null }
    finally { Remove-Item env:GLAZELINE_RESAVE_DIR -ErrorAction SilentlyContinue }
    $results += Report ($LASTEXITCODE -eq 0) "T1a: the writer ran (exit $LASTEXITCODE)"
    $results += Report (Same-Bytes $origA (Join-Path $resave "ticker.json")) "T1b: Ticker saves byte for byte"
    $results += Report (Same-Bytes $origB (Join-Path $resave "ticker-copy.json")) "T1c: Ticker Copy saves byte for byte"
    $old = Get-Content (Join-Path $resave "old-ticker.json") -Raw -Encoding UTF8 | ConvertFrom-Json
    $results += Report ((-not (Has-Key (Widget-Item $old "brand") "color")) -and (-not (Has-Key (Widget-Item $old "clock") "color"))) `
        "T1d: the format 1 layout saves without brand.color / clock.color"
    $oc = Get-Content (Join-Path $resave "old-colored.json") -Raw -Encoding UTF8 | ConvertFrom-Json
    $results += Report (((Widget-Item $oc "brand").color -eq $PICK_BRAND) -and ((Widget-Item $oc "clock").color -eq $PICK_CLOCK)) `
        "T1e: a format 1 layout's brand_chrome.color / clock_chrome.color are read and saved as the items' color"

    $ctx = Boot-Editor -ProfileName "Ticker" -TracePath $tracePath -WindowW 1920 -WindowH 1000 -AutoFit -NoOverlay -DataDir $data
    try {
        $r = $null
        for ($i = 0; $i -lt 40 -and $null -eq $r; ++$i) { Start-Sleep -Milliseconds 100; $r = Chrome-Rect "clock" }
        if ($null -eq $r) { throw "INFRA -- no clock on the strip" }

        # T3
        Check-Colors "T3" "Ticker at start:" $SHARED_BRAND $SHARED_CLOCK

        # T2: both Text cards' help lines.
        Click-Rect (Chrome-Rect "brand")
        $results += Expect-Trace $tracePath 'card-text key=chrome\.text summary="" caption="Text color is for this layout\."' "T2a: brand Text card"
        Click-Rect (Chrome-Rect "clock")
        $results += Expect-Trace $tracePath 'card-text key=chrome\.clock\.text summary="" caption="Size, weight and text color are for this layout\."' "T2b: clock Text card"

        # T4
        $undoBefore = Count-Trace 'brand-text-color draft'
        Pick-TextColor "brand" "BrandTextColor" $PICK_BRAND
        Pick-TextColor "clock" "ClockTextColor" $PICK_CLOCK
        $results += Report ((Count-Trace 'brand-text-color draft') -eq $undoBefore + 1) "T4c: one brand color draft"
        $results += Report ((Count-Trace 'clock-text-color draft') -eq 1) "T4d: one clock color draft"
        Check-Colors "T4" "Ticker after picking:" $PICK_BRAND $PICK_CLOCK

        # T5
        Post-Command $CMD_SAVE
        $j = Get-Content $pathA -Raw -Encoding UTF8 | ConvertFrom-Json
        $results += Report ((Widget-Item $j "brand").color -eq $PICK_BRAND) ("T5a: Ticker's brand item color = '{0}'" -f (Widget-Item $j "brand").color)
        $results += Report ((Widget-Item $j "clock").color -eq $PICK_CLOCK) ("T5b: Ticker's clock item color = '{0}'" -f (Widget-Item $j "clock").color)
        $results += Report (Same-Bytes $origColors $colorsPath) "T5c: colors.json unchanged"

        # T6
        Post-Command (Layout-Cmd "ticker-copy.json")
        Check-Colors "T6" "Ticker Copy:" $SHARED_BRAND $SHARED_CLOCK
        Post-Command (Layout-Cmd "ticker.json")
        Check-Colors "T6c" "Ticker again:" $PICK_BRAND $PICK_CLOCK
        Post-Command (Layout-Cmd "ticker-copy.json")
        Check-Colors "T6d" "Ticker Copy again:" $SHARED_BRAND $SHARED_CLOCK
        Post-Command (Layout-Cmd "old-ticker.json")
        Check-Colors "T6e" "the format 1 layout:" $SHARED_BRAND $SHARED_CLOCK
        $results += Report ((Same-Bytes $origB $pathB) -and (Same-Bytes $origOld $pathOld)) "T6f: Ticker Copy's and the format 1 layout's files unchanged"

        # T7
        Post-Command (Layout-Cmd "ticker.json")
        Post-Command $CMD_UNDO
        Post-Command $CMD_UNDO
        Post-Command $CMD_SAVE
        $results += Report (Same-Bytes $origA $pathA) "T7c: two Undos and Save give the original Ticker file byte for byte"
        $results += Report (Same-Bytes $origColors $colorsPath) "T7d: colors.json unchanged"
        Check-Colors "T7" "Ticker after Undo:" $SHARED_BRAND $SHARED_CLOCK
    }
    finally { Stop-Editor -Ctx $ctx }
}
finally {
    Remove-Item env:GLAZELINE_COLORS_PATH -ErrorAction SilentlyContinue
    if ($null -ne $savedDataDir) { $env:GLAZELINE_DATA_DIR = $savedDataDir }
    else { Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue }
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
Write-Output "  See trace at: $tracePath"
exit 1
