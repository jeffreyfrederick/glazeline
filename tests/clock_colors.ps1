# ──────────────────────────────────────────────────────────────────────
# clock_colors.ps1 -- the clock's Colors pill and Background card, as the brand's.
#
# Works on a copy of assets (tests\_runs\clock_colors_data), "Ticker" layout, with that copy's
# colors.json (GLAZELINE_COLORS_PATH) clock.background set to blue: a new clock background
# starts from it. Real default
# view: -AutoFit -NoOverlay. The shipped ticker.json saves byte for byte (format2_roundtrip
# R5), so the file before the change is the file Undo must give back.
#
#   V1 = selecting the clock shows Format, Colors, Shadow
#   V2 = Colors reveals the clock's Background card (chrome.clock.background); its caption
#        ends "The Overlay card draws over this color."
#   V3 = the card has its switch (BackgroundEnabled, zone "clock") and the TEXT card keeps
#        Text color (ClockTextColor)
#   V4 = the switch creates effects.regions.clock's background entry (one override)
#   V5 = the strip's pixels in the clock change to the blue (they were the dark strip)
#   V6 = Save writes effects.regions.clock.background {enabled true, the blue}
#   V7 = Undo, then Save: the layout file is the original, byte for byte
#   V8 = and the clock's pixels are back to what they were
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
Add-Type -AssemblyName System.Drawing

$scenarioName = "clock_colors"
$runDir    = Join-Path $PSScriptRoot "_runs\$scenarioName"
$tracePath = Join-Path $runDir "$scenarioName.log"
New-Item -ItemType Directory -Force $runDir | Out-Null
$results = @()

$WM_COMMAND = 0x0111
$CMD_SAVE   = 9
$CMD_UNDO   = 12
$BLUE_HEX   = "#0050FF"
$OVERLAY_NOTE = "The Overlay card draws over this color."   # the Background card's last caption line
# Rows sampled: near the bottom of the clock, below its top-dark overlay and the time, inside
# the selection outline. Columns: the middle half of the clock.
$BAND_FROM_BOTTOM = 7
$BAND_ROWS        = 3
# How far the clock's color must move, and how close Undo must bring it back (0..255 levels).
$CHANGED_LEVELS = 60
$SAME_LEVELS    = 3
$POINTER_AWAY   = @{ X = 960; Y = 900 }   # a canvas point well below the strip

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-QuickPill([string]$label) {
    $pat = '\[editor\] quickbar-rect label="' + [regex]::Escape($label) + '" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pat) { $m = $Matches.Clone() } }
    if ($null -eq $m) { return $null }
    return @{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
}
function Click-Rect($ctx, $r) {
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Get-Clock {
    $m = $null
    foreach ($l in Get-Content $tracePath) {
        if ($l -match 'chrome-rect which=clock stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') { $m = $Matches.Clone() }
    }
    if ($null -eq $m) { return $null }
    return @{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
}
# Mean R, G, B of the clock's sample band.
function Get-ClockColor($ctx, $k, [string]$name) {
    [SmokeP]::PostMessageW($ctx.Hwnd, 0x0200, [IntPtr]0, (MakeLParam $POINTER_AWAY.X $POINTER_AWAY.Y)) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd | Out-Null
    Start-Sleep -Milliseconds 300
    $png = Join-Path $runDir "$name.png"
    Capture-Rect -Hwnd $ctx.Hwnd -Rect $k -OutPath $png | Out-Null
    $bmp = [System.Drawing.Bitmap]::new($png)
    try {
        [double]$sr = 0; [double]$sg = 0; [double]$sb = 0; [int]$cnt = 0
        for ($y = $k.H - $BAND_FROM_BOTTOM; $y -lt $k.H - $BAND_FROM_BOTTOM + $BAND_ROWS; ++$y) {
            for ($x = [int]($k.W / 4); $x -lt [int](3 * $k.W / 4); ++$x) {
                $c = $bmp.GetPixel($x, $y); $sr += $c.R; $sg += $c.G; $sb += $c.B; ++$cnt
            }
        }
        return @(($sr / $cnt), ($sg / $cnt), ($sb / $cnt))
    } finally { $bmp.Dispose() }
}
function Max-Diff($a, $b) { return [Math]::Max([Math]::Abs($a[0] - $b[0]), [Math]::Max([Math]::Abs($a[1] - $b[1]), [Math]::Abs($a[2] - $b[2]))) }
function Fmt($c) { return "({0:N0},{1:N0},{2:N0})" -f $c[0], $c[1], $c[2] }

$data = New-AssetsCopy -Name $scenarioName
$colorsPath = Join-Path $data "colors.json"
$colors = [IO.File]::ReadAllText($colorsPath)
$colors = [regex]::Replace($colors, '("clock"\s*:\s*\{\s*"background"\s*:\s*)"[^"]*"', ('$1"' + $BLUE_HEX + '"'), 1)
[IO.File]::WriteAllText($colorsPath, $colors, (New-Object System.Text.UTF8Encoding $false))
Set-Content (Join-Path $data "settings.json") '{"profile":"Ticker"}' -NoNewline
$profilePath = Join-Path $data "profiles\ticker.json"
$original = [IO.File]::ReadAllBytes($profilePath)

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_COLORS_PATH = $colorsPath   # colors.json is not read from the data folder
$ctx = Boot-Editor -ProfileName "Ticker" -TracePath $tracePath -WindowW 1920 -WindowH 1000 -AutoFit -NoOverlay -DataDir $data
try {
    $k = $null
    for ($i = 0; $i -lt 40 -and $null -eq $k; ++$i) { Start-Sleep -Milliseconds 100; $k = Get-Clock }
    if ($null -eq $k -or $k.W -le 0) { throw "INFRA -- no clock on the strip" }
    $before = Get-ClockColor $ctx $k "before"
    Click-Rect $ctx $k

    # V1
    $labels = @("Format", "Colors", "Shadow") | Where-Object { $null -ne (Get-QuickPill $_) }
    $results += Report (@($labels).Count -eq 3) ("V1: clock pills '{0}'" -f ($labels -join ","))

    # V2
    $colorsPill = Get-QuickPill "Colors"
    if ($null -ne $colorsPill) { Click-Rect $ctx $colorsPill }
    $results += Expect-Trace $tracePath '\[editor\] quickbar-action label="Colors"' "V2a"
    $results += Expect-Trace $tracePath '\[inspector\] reveal key=chrome\.clock\.background' "V2b"
    $results += Expect-Trace $tracePath ('\[inspector\] card-text key=chrome\.clock\.background summary="[^"]*" caption="[^"]*' +
                                         [regex]::Escape($OVERLAY_NOTE) + '"') "V2c"

    # V3
    $sw = Get-FieldRect -TracePath $tracePath -FieldId "BackgroundEnabled" -Zone "clock"
    $results += Report ($null -ne $sw) "V3a: the clock's Background switch"
    $results += Report ($null -ne (Get-FieldRect -TracePath $tracePath -FieldId "ClockTextColor" -Zone "clock")) "V3b: the Text color well"

    # V4
    if ($null -ne $sw) { Click-Rect $ctx $sw }
    $results += Expect-Trace $tracePath 'effects-override-created field=BackgroundEnabled profile=\d+ zone="clock" kind=background' "V4"
    Capture-Window -Hwnd $ctx.Hwnd -OutPath (Join-Path $runDir "background_card.png")

    # V5
    $after = Get-ClockColor $ctx $k "after"
    $blue = ($after[2] -gt $after[0] + $CHANGED_LEVELS) -and ((Max-Diff $after $before) -ge $CHANGED_LEVELS)
    $results += Report $blue ("V5: clock was {0}, now {1} (blue, moved >= {2})" -f (Fmt $before), (Fmt $after), $CHANGED_LEVELS)

    # V6
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $saved = [IO.File]::ReadAllText($profilePath) | ConvertFrom-Json
    $bg = $saved.effects.regions.clock.background
    $results += Report (($null -ne $bg) -and $bg.enabled -and ("$($bg.gradient)" -match ($BLUE_HEX.TrimStart('#')))) `
        ("V6: effects.regions.clock.background = {0}" -f ($bg | ConvertTo-Json -Compress))

    # V7
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $same = [System.Linq.Enumerable]::SequenceEqual([byte[]]$original, [byte[]][IO.File]::ReadAllBytes($profilePath))
    $results += Report $same "V7: one Undo and Save give the original layout file byte for byte"

    # V8
    $undone = Get-ClockColor $ctx $k "undone"
    $results += Report ((Max-Diff $undone $before) -le $SAME_LEVELS) ("V8: clock back to {0} (was {1})" -f (Fmt $undone), (Fmt $before))
}
finally {
    Stop-Editor -Ctx $ctx
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item env:GLAZELINE_COLORS_PATH -ErrorAction SilentlyContinue
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
Write-Output "  See trace at: $tracePath"
exit 1
