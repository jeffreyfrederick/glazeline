# ──────────────────────────────────────────────────────────────────────
# size_typed_minimum.ps1 -- the 24 px minimum for typed sizes (format 2 step 5, decision 4).
# A typed value under 24 is set to 24 and the SIZE card says so; one that would push another
# item under 24 stops at the most it can be, also said; a value that changes nothing leaves
# the file alone; a file that already holds a size under 24 is shown as it is and the status
# line names it. Works on fresh copies of assets.
#
# Ticker with Alerts (alerts 240, headlines Fill, clock 140, strip 1280):
#   M1 alerts typed 10: saved 24, note "Set to 24 px: nothing can be smaller than 24 px."
#   M2 alerts typed 5 again: the note again; the file is byte for byte the same and no undo
#      step was made (one Undo goes back to 240)
#   M3 alerts typed 2000: stops at 1116 (1280 less the clock 140, less 24 for headlines),
#      note "Stopped at 1116 px: the other items need the rest."
#   M4 the clock typed 5000: stops at 1016 (1280 less alerts 240 and 24 for headlines), with
#      the same note
#   M5 alerts' Height Fixed, typed 100: stops at 48, "Stopped at 48 px: the strip is only that
#      tall."
# The same layout with alerts written as 10 wide:
#   M6 shown as it is (the card says 10), the status line names it, and the file is unchanged
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")
. (Join-Path $PSScriptRoot "_size_helpers.ps1")

$scenarioName = "size_typed_minimum"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR

function Alerts-Width($j) { return Size-Key (Find-Item $j.strip.items "alerts") "width" }

try {
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Ticker with Alerts"
    $script:ctx = Boot-ShippedSize "Ticker with Alerts" $data
    try {
        $null = Save-And-Read $path

        # M1
        Click-Row "alerts"
        Type-Size "SizeW" "10" "alerts"
        $note = Last-SizeNote
        $c = Last-SizeCard
        $j = Save-And-Read $path
        $results += Report ((Alerts-Width $j) -eq "24" -and $note -eq "Set to 24 px: nothing can be smaller than 24 px.") `
            "M1 typed 10: width=$(Alerts-Width $j) note='$note'"
        $results += Report ($c -and $c.Note -eq $note) "M1 the card shows the note: '$($c.Note)'"

        # M2
        $before = Get-Content $path -Raw
        $mark = Get-TraceMark $script:tracePath
        Type-Size "SizeW" "5" "alerts"
        $again = Wait-Trace -TracePath $script:tracePath -Since $mark -Pattern 'size-note axis=width value=24 text="Set to 24 px' -NoThrow
        $j = Save-And-Read $path
        $results += Report ($null -ne $again -and (Get-Content $path -Raw) -eq $before) "M2 typed 5: noted again, file unchanged"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Alerts-Width $j) -eq "240") "M2 no extra undo step: one Undo gives width=$(Alerts-Width $j)"

        # M3
        Click-Row "alerts"
        Type-Size "SizeW" "2000" "alerts"
        $note = Last-SizeNote
        $j = Save-And-Read $path
        $results += Report ((Alerts-Width $j) -eq "1116" -and $note -eq "Stopped at 1116 px: the other items need the rest.") `
            "M3 typed 2000: width=$(Alerts-Width $j) note='$note'"
        Post-Command $CMD_UNDO

        # M4
        Click-Row "Clock"
        Type-Size "ChromeWidth" "5000" "clock"
        $note = Last-SizeNote
        $j = Save-And-Read $path
        $cw = Size-Key (Find-Item $j.strip.items "clock") "width"
        $results += Report ($cw -eq "1016" -and $note -eq "Stopped at 1016 px: the other items need the rest.") "M4 clock typed 5000: width=$cw note='$note'"
        Post-Command $CMD_UNDO

        # M5
        Click-Row "alerts"
        Click-Kind "HeightKind" "Fixed" "alerts"
        Type-Size "SizeH" "100" "alerts"
        $note = Last-SizeNote
        $j = Save-And-Read $path
        $ah = Size-Key (Find-Item $j.strip.items "alerts") "height"
        $results += Report ($ah -eq "48" -and $note -eq "Stopped at 48 px: the strip is only that tall.") "M5 height typed 100: height=$ah note='$note'"
    }
    finally { Stop-Editor -Ctx $script:ctx }

    # M6: a file that already holds a size under 24.
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Ticker with Alerts"
    $text = (Get-Content $path -Raw) -replace '\{ "zone": "alerts", "width": 240 \}', '{ "zone": "alerts", "width": 10 }'
    Set-Content -Path $path -Value $text -NoNewline -Encoding UTF8
    $before = Get-Content $path -Raw
    $script:ctx = Boot-ShippedSize "Ticker with Alerts" $data
    try {
        Click-Row "alerts"
        $c = Last-SizeCard
        $status = Last-Line 'status-note text="[^"]*under the 24 px minimum'
        $results += Report ($c -and $c.Key -eq "alerts" -and $c.W -eq "fixed" -and $c.NowW -eq 10) "M6 shown as it is: now=$($c.NowW)"
        $results += Report ($null -ne $status) "M6 the status line names it: '$status'"
        $results += Report ((Get-Content $path -Raw) -eq $before) "M6 file unchanged"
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
