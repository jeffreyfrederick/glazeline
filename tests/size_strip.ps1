# ──────────────────────────────────────────────────────────────────────
# size_strip.ps1 -- the strip's Width and Height on its SIZE card (format 2 step 5): Fixed (a
# typed number) or Fill (the window size, written "fill"), and a strip typed smaller than its
# items need stops where they fit, saying so. Works on fresh copies of assets.
#
# Ticker with Alerts (alerts 240, headlines Fill, clock 140; strip 1280 x 48, Across):
#   T1 typed Width 300: set to 404 (240 + 24 for headlines + 140), note "Set to 404 px: the
#      items on the strip need that much."; Undo: 1280; typed 5: the same
#   T2 typed Height 10: set to 24, "Set to 24 px: nothing can be smaller than 24 px."; Undo
#   T3 Width Fill: saved "fill", the card says Fill; Fixed again: saved the window's width, a
#      number; two Undos: 1280
# Dashboard (Stacked: an Across container of three Fill zones, then headlines 64 tall; gap 4):
#   T4 typed Height 50: set to 92 (24 + 4 + 64), the same note; Undo: 320
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")
. (Join-Path $PSScriptRoot "_size_helpers.ps1")

$scenarioName = "size_strip"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR
$fitNote = "the items on the strip need that much."

try {
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Ticker with Alerts"
    $script:ctx = Boot-ShippedSize "Ticker with Alerts" $data
    try {
        $null = Save-And-Read $path

        # T1
        Click-StripRow
        Type-Size "SizeW" "300"
        $note = Last-SizeNote
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.width)" -eq "404" -and $note -eq "Set to 404 px: $fitNote") "T1 typed 300: width=$($j.strip.width) note='$note'"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.width)" -eq "1280") "T1 Undo: width=$($j.strip.width)"
        # Under 24 too: the items' need is still the reason.
        Click-StripRow
        Type-Size "SizeW" "5"
        $note = Last-SizeNote
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.width)" -eq "404" -and $note -eq "Set to 404 px: $fitNote") "T1 typed 5: width=$($j.strip.width) note='$note'"
        Post-Command $CMD_UNDO

        # T2
        Click-StripRow
        Type-Size "SizeH" "10"
        $note = Last-SizeNote
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.height)" -eq "24" -and $note -eq "Set to 24 px: nothing can be smaller than 24 px.") "T2 typed 10: height=$($j.strip.height) note='$note'"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.height)" -eq "48") "T2 Undo: height=$($j.strip.height)"

        # T3
        Click-StripRow
        Click-Kind "WidthKind" "Fill"
        $c = Last-SizeCard
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.width)" -eq "fill" -and $c.W -eq "fill") "T3 Width Fill: width=$($j.strip.width) card=$($c.W) now=$($c.NowW)"
        Click-Kind "WidthKind" "Fixed"
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.width)" -match '^\d+$') "T3 Fixed again saves a number: width=$($j.strip.width)"
        Post-Command $CMD_UNDO
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.width)" -eq "1280") "T3 two Undos: width=$($j.strip.width)"
    }
    finally { Stop-Editor -Ctx $script:ctx }

    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Dashboard"
    $script:ctx = Boot-ShippedSize "Dashboard" $data
    try {
        $null = Save-And-Read $path
        Click-StripRow
        Type-Size "SizeH" "50"
        $note = Last-SizeNote
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.height)" -eq "92" -and $note -eq "Set to 92 px: $fitNote") "T4 typed 50: height=$($j.strip.height) note='$note'"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ("$($j.strip.height)" -eq "320") "T4 Undo: height=$($j.strip.height)"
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
