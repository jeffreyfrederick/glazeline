# ──────────────────────────────────────────────────────────────────────
# size_card_items.ps1 -- the SIZE card on every kind of item (format 2 step 5, picture 21):
# Width and Height, each Fixed (a typed number) or Fill, saved exactly as decision 2 says (a
# bare number, "fill" or { "fill": n }), each change one Undo step. Works on a fresh copy of
# assets.
#
# Ticker with Alerts (alerts 240, headlines Fill, clock 140, strip 1280 x 48):
#   Z1 alerts: the card shows Width Fixed, Height Fill; typed 300 saves "width": 300; Undo 240
#   Z2 alerts: Height Fixed saves "height": 48; Undo: no height key ("fill")
#   Z3 headlines: Width Fixed saves its width now, a number; Undo: no width key
#   W1 clock: typed Width 160 saves 160; Undo 140
#   W2 clock: Height Fixed saves a number; typed Height 30 saves 30; two Undos: no height key
#   W3 clock: Width Fill is dimmed (a widget's width stays Fixed for now) and "Width stays
#      Fixed for now." shows under the Width row before any click; a click on Fill changes
#      nothing in the file and makes no undo step
#   S1 strip: Width Fill saves "width": "fill"; Undo 1280
#   S2 strip: typed Height 64 saves 64; Undo 48
# Dashboard (its top container is Across, in a Stacked strip):
#   C1 container: Height Fixed saves a number; typed 200 saves 200; two Undos: no height key
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")
. (Join-Path $PSScriptRoot "_size_helpers.ps1")

$scenarioName = "size_card_items"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR

try {
    # ═══ Ticker with Alerts ═══
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Ticker with Alerts"
    $script:ctx = Boot-ShippedSize "Ticker with Alerts" $data
    try {
        $j0 = Save-And-Read $path
        $raw0 = Get-Content $path -Raw

        # Z1
        Click-Row "alerts"
        $c = Last-SizeCard
        $results += Report ($c -and $c.Which -eq "zone" -and $c.Key -eq "alerts" -and $c.W -eq "fixed" -and $c.H -eq "fill") `
            "Z1 alerts card: which=$($c.Which) w=$($c.W) h=$($c.H)"
        Type-Size "SizeW" "300" "alerts"
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "alerts") "width") -eq "300") `
            "Z1 typed 300 saved: width=$(Size-Key (Find-Item $j.strip.items 'alerts') 'width')"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "alerts") "width") -eq "240") "Z1 Undo: width=$(Size-Key (Find-Item $j.strip.items 'alerts') 'width')"

        # Z2
        Click-Row "alerts"
        Click-Kind "HeightKind" "Fixed" "alerts"
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "alerts") "height") -eq "48") "Z2 Height Fixed saved: height=$(Size-Key (Find-Item $j.strip.items 'alerts') 'height')"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "alerts") "height") -eq "-") "Z2 Undo: height=$(Size-Key (Find-Item $j.strip.items 'alerts') 'height')"

        # Z3
        Click-Row "headlines"
        Click-Kind "WidthKind" "Fixed" "headlines"
        $j = Save-And-Read $path
        $hw = Size-Key (Find-Item $j.strip.items "headlines") "width"
        $results += Report ($hw -match '^\d+$' -and [int]$hw -gt 24) "Z3 headlines Width Fixed saved a number: width=$hw"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "headlines") "width") -eq "-") "Z3 Undo: width=$(Size-Key (Find-Item $j.strip.items 'headlines') 'width')"

        # W1
        Click-Row "Clock"
        $c = Last-SizeCard
        $results += Report ($c -and $c.Which -eq "clock" -and $c.W -eq "fixed" -and $c.H -eq "fill" -and $c.NowW -eq 140) `
            "W1 clock card: which=$($c.Which) w=$($c.W) h=$($c.H) now=$($c.NowW)"
        Type-Size "ChromeWidth" "160" "clock"
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "clock") "width") -eq "160") "W1 typed 160 saved: width=$(Size-Key (Find-Item $j.strip.items 'clock') 'width')"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "clock") "width") -eq "140") "W1 Undo: width=$(Size-Key (Find-Item $j.strip.items 'clock') 'width')"

        # W2
        Click-Row "Clock"
        Click-Kind "HeightKind" "Fixed" "clock"
        $j = Save-And-Read $path
        $ch = Size-Key (Find-Item $j.strip.items "clock") "height"
        $results += Report ($ch -match '^\d+$') "W2 clock Height Fixed saved a number: height=$ch"
        Type-Size "ChromeHeight" "30" "clock"
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "clock") "height") -eq "30") "W2 typed 30 saved: height=$(Size-Key (Find-Item $j.strip.items 'clock') 'height')"
        Post-Command $CMD_UNDO
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "clock") "height") -eq "-") "W2 two Undos: height=$(Size-Key (Find-Item $j.strip.items 'clock') 'height')"

        # W3 (every step so far is undone, so an Undo here has nothing to take back)
        Click-Row "Clock"
        $before = Get-Content $path -Raw
        $seg = Size-Visible { Get-SegmentRect -TracePath $script:tracePath -FieldId "WidthKind" -Choice "Fill" -Zone "clock" }
        $segLine = Last-Line 'segment-rect field=WidthKind choice="Fill" chosen=0 zone="clock" .*'
        $results += Report ($null -ne $seg -and $segLine -match ' disabled=1') "W3 the clock's Width Fill segment is dimmed: '$segLine'"
        $fixedCap = Last-Line 'size-caption which=clock row=fixed .* text="Width stays Fixed for now."'
        $results += Report ($null -ne $fixedCap) "W3 the note shows before any click: '$fixedCap'"
        $wRow = Size-Visible { Get-FieldRect -TracePath $script:tracePath -FieldId "WidthKind" -Zone "clock" }
        $hRow = Get-FieldRect -TracePath $script:tracePath -FieldId "HeightKind" -Zone "clock"
        $capY = if ($fixedCap -match ' y=(-?\d+) ') { [int]$Matches[1] } else { -1 }
        $results += Report ($wRow -and $hRow -and $capY -gt $wRow.Y -and $capY -lt $hRow.Y) `
            "W3 the note is under the Width row: width y=$($wRow.Y) note y=$capY height y=$($hRow.Y)"
        Click-At -Hwnd $script:ctx.Hwnd -X ($seg.X + [int]($seg.W / 2)) -Y ($seg.Y + [int]($seg.H / 2))
        Sync-Editor -Hwnd $script:ctx.Hwnd
        $c = Last-SizeCard
        $results += Report ($c -and $c.Which -eq "clock" -and $c.W -eq "fixed") "W3 a click on Fill leaves Width Fixed: w=$($c.W)"
        $results += Report ($null -ne (Last-Line 'size-caption which=clock row=fixed .* text="Width stays Fixed for now."')) "W3 the note still shows after the click"
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "clock") "width") -eq "140" -and (Get-Content $path -Raw) -eq $before) `
            "W3 file unchanged: width=$(Size-Key (Find-Item $j.strip.items 'clock') 'width')"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Get-Content $path -Raw) -eq $before) "W3 no undo step: Undo changes nothing"

        # S1
        Click-StripRow
        $c = Last-SizeCard
        $results += Report ($c -and $c.Which -eq "strip" -and $c.W -eq "fixed" -and $c.H -eq "fixed" -and $c.NowW -eq 1280 -and $c.NowH -eq 48) `
            "S1 strip card: w=$($c.W) h=$($c.H) now=$($c.NowW)x$($c.NowH)"
        Click-Kind "WidthKind" "Fill"
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.width)" -eq "fill") "S1 strip Width Fill saved: width=$($j.strip.width)"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.width)" -eq "1280") "S1 Undo: width=$($j.strip.width)"

        # S2
        Click-StripRow
        Type-Size "SizeH" "64"
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.height)" -eq "64") "S2 typed strip height 64 saved: height=$($j.strip.height)"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.height)" -eq "48" -and (Strip-Flat $j) -eq (Strip-Flat $j0)) "S2 Undo: height=$($j.strip.height)"
        $results += Report ((Get-Content $path -Raw) -eq $raw0) "Ticker with Alerts saves as it started after every Undo"
    }
    finally { Stop-Editor -Ctx $script:ctx }

    # ═══ Dashboard ═══
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Dashboard"
    $script:ctx = Boot-ShippedSize "Dashboard" $data
    try {
        $null = Save-And-Read $path
        Click-Row "Container · Across"
        $c = Last-SizeCard
        $results += Report ($c -and $c.Which -eq "container" -and $c.W -eq "fill" -and $c.H -eq "fill") "C1 container card: w=$($c.W) h=$($c.H)"
        Click-Kind "HeightKind" "Fixed"
        $j = Save-And-Read $path
        $top = @($j.strip.items)[0]
        $results += Report ((Size-Key $top "height") -match '^\d+$') "C1 Height Fixed saved a number: height=$(Size-Key $top 'height')"
        Type-Size "SizeH" "200"
        $j = Save-And-Read $path
        $top = @($j.strip.items)[0]
        $results += Report ((Size-Key $top "height") -eq "200") "C1 typed 200 saved: height=$(Size-Key $top 'height')"
        Post-Command $CMD_UNDO
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $top = @($j.strip.items)[0]
        $results += Report ((Size-Key $top "height") -eq "-") "C1 two Undos: height=$(Size-Key $top 'height')"
    }
    finally { Stop-Editor -Ctx $script:ctx }
}
finally {
    if ($null -ne $savedDataDir) { $env:GLAZELINE_DATA_DIR = $savedDataDir } else { Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue }
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) checks failed)"
exit 1
