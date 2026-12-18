# ──────────────────────────────────────────────────────────────────────
# size_fill_weight.ps1 -- a Fill item's share of the leftover (format 2 step 5): typed in the
# SIZE card's Share row and saved as { "fill": n } (1 is written "fill"). Works on a fresh copy
# of assets.
#
# Dashboard, its Across container (weather, markets, alerts, all Fill):
#   F1 Developer view: weather's card shows Share 1
#   F2 typed Share 2 saves weather's "width": { "fill": 2 }, and weather gets about twice
#      markets' width
#   F3 Undo: weather has no width key again
#   F4 Redo, save, and a fresh start without Developer view: weather's card still shows the
#      Share row (it is not 1), markets' does not
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")
. (Join-Path $PSScriptRoot "_size_helpers.ps1")

$scenarioName = "size_fill_weight"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR

function Share-Rect([string]$zone) {
    return Get-FieldRect -TracePath $script:tracePath -FieldId "FillWeight" -Zone $zone
}

try {
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Dashboard"
    $script:ctx = Boot-ShippedSize "Dashboard" $data -DeveloperView
    try {
        $null = Save-And-Read $path
        Click-Row "weather"
        $c = Last-SizeCard
        $results += Report ($c -and $c.Key -eq "weather" -and $c.W -eq "fill" -and $c.Share -eq 1 -and $null -ne (Share-Rect "weather")) `
            "F1 weather shows Share $($c.Share)"
        Type-Size "FillWeight" "2" "weather"
        $j = Save-And-Read $path
        $ww = Size-Key (Find-Item $j.strip.items "weather") "width"
        $results += Report ($ww -eq "fill:2") "F2 saved weather width: $ww"
        $w = Get-ZoneRect -TracePath $script:tracePath -Zone "weather"
        $m = Get-ZoneRect -TracePath $script:tracePath -Zone "markets"
        $results += Report ([Math]::Abs($w.W - 2 * $m.W) -le 2) "F2 weather $($w.W) px, markets $($m.W) px"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "weather") "width") -eq "-") "F3 Undo: width=$(Size-Key (Find-Item $j.strip.items 'weather') 'width')"
        Post-Command $CMD_REDO
        $j = Save-And-Read $path
        $results += Report ((Size-Key (Find-Item $j.strip.items "weather") "width") -eq "fill:2") "F4 Redo: width=$(Size-Key (Find-Item $j.strip.items 'weather') 'width')"
    }
    finally { Stop-Editor -Ctx $script:ctx }

    $script:ctx = Boot-ShippedSize "Dashboard" $data
    try {
        Click-Row "weather"
        $c = Last-SizeCard
        $results += Report ($c -and $c.Share -eq 2 -and $null -ne (Share-Rect "weather")) "F4 without Developer view weather shows Share $($c.Share)"
        Click-Row "markets"
        $c = Last-SizeCard
        $results += Report ($c -and $c.Key -eq "markets" -and $null -eq (Share-Rect "markets")) "F4 markets (share 1) shows no Share row"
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
