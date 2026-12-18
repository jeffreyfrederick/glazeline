# ──────────────────────────────────────────────────────────────────────
# size_free.ps1 -- "N px free" when every item along a container is Fixed and the container
# is bigger (format 2 step 5, decision 5), the one-click ways back to Fill, and the left
# list's sizes along each container's direction. Works on fresh copies of assets.
#
# Ticker with Alerts (alerts 240, headlines Fill, clock 140; the strip's items have 1140 px):
#   N1 headlines typed Width 600 (Fixed first): headlines' card says 300 px free in the strip,
#      the left list says "The strip has 300 px free.", the strip's card has it as its own
#      with "Make last item Fill"; the strip's card reads Width, Height, the "At least 24 px"
#      help line, "300 px free", then the button last; headlines' card has the help line
#      above its free note
#   N2 Make last item Fill: headlines is Fill again (no width key), nothing is free, the left
#      list's line is gone; Undo: 600 again
#   N3 headlines' own Fill segment is the other one click back: no width key, nothing free
# Dashboard (a Stacked strip holding an Across container and headlines 64 tall):
#   L1 the left list: headlines "64 tall", the container "Fill", weather "Fill"
#   L2 weather typed Width 200: its row says "200" (a width, in an Across container)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")
. (Join-Path $PSScriptRoot "_size_helpers.ps1")

$scenarioName = "size_free"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR

function Row-Size([string]$name) {
    $l = Last-Line ("left-row group=\w+ name=`"" + [regex]::Escape($name) + "`" selected=\d .* size=`"([^`"]*)`"")
    if ($l -and $l -match 'size="([^"]*)"') { return $Matches[1] }
    return $null
}
function Left-Caption {
    $l = Last-Line 'left-caption text="([^"]*)"'
    if ($l -and $l -match 'text="([^"]*)"') { return $Matches[1] }
    return ""
}
function Headlines-Width($j) { return Size-Key (Find-Item $j.strip.items "headlines") "width" }

try {
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Ticker with Alerts"
    $script:ctx = Boot-ShippedSize "Ticker with Alerts" $data
    try {
        $null = Save-And-Read $path

        # N1
        Click-Row "headlines"
        Click-Kind "WidthKind" "Fixed" "headlines"
        Type-Size "SizeW" "600" "headlines"
        $c = Last-SizeCard
        $results += Report ($c -and $c.Key -eq "headlines" -and $c.Free -eq 300 -and $c.Own -eq 0) "N1 headlines' card: free=$($c.Free) own=$($c.Own)"
        $cap = Left-Caption
        $results += Report ($cap.EndsWith("The strip has 300 px free.")) "N1 left list: '$cap'"
        Click-StripRow
        $c = Last-SizeCard
        $btn = Last-Line 'button label="Make last item Fill"'
        $results += Report ($c -and $c.Which -eq "strip" -and $c.Free -eq 300 -and $c.Own -eq 1 -and $null -ne $btn) "N1 strip card: free=$($c.Free) own=$($c.Own) button=$([bool]$btn)"
        # N1 order: Width and Height rows, the help line, "N px free", the button last.
        $null = Size-Visible { $l = Last-Line 'button label="Make last item Fill" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'; if ($l -and $l -match ' x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') { @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] } } }
        $ys = [ordered]@{}
        foreach ($f in @("WidthKind", "HeightKind")) {
            $l = Last-Line "field-rect field=$f profile=\d+ zone=`"`" x=-?\d+ y=(-?\d+) "
            $ys[$f] = if ($l -and $l -match ' y=(-?\d+) ') { [int]$Matches[1] } else { $null }
        }
        foreach ($row in @("help", "free")) {
            $l = Last-Line "size-caption which=strip row=$row x=-?\d+ y=(-?\d+) "
            $ys[$row] = if ($l -and $l -match ' y=(-?\d+) ') { [int]$Matches[1] } else { $null }
        }
        $l = Last-Line 'button label="Make last item Fill" x=-?\d+ y=(-?\d+) '
        $ys.button = if ($l -and $l -match ' y=(-?\d+) ') { [int]$Matches[1] } else { $null }
        $freeLine = Last-Line 'size-caption which=strip row=free '
        $helpLine = Last-Line 'size-caption which=strip row=help '
        $v = @($ys.Values)
        $inOrder = ($v | Where-Object { $null -eq $_ }).Count -eq 0
        for ($i = 1; $i -lt $v.Count; ++$i) { if ($v[$i] -le $v[$i - 1]) { $inOrder = $false } }
        $order = ($ys.Keys | ForEach-Object { "$_=$($ys[$_])" }) -join " "
        $results += Report ($inOrder -and $helpLine -match 'At least 24 px' -and $freeLine -match '300 px free') "N1 strip card order: $order"
        # The item's card: the help line, then the free note.
        Click-Row "headlines"
        $hy = Last-Line 'size-caption which=zone row=help x=-?\d+ y=(-?\d+) '
        $fy = Last-Line 'size-caption which=zone row=free x=-?\d+ y=(-?\d+) .*Fill uses it'
        $hyv = if ($hy -match ' y=(-?\d+) ') { [int]$Matches[1] } else { $null }
        $fyv = if ($fy -match ' y=(-?\d+) ') { [int]$Matches[1] } else { $null }
        $results += Report ($null -ne $hyv -and $null -ne $fyv -and $fyv -gt $hyv) "N1 headlines' card order: help y=$hyv free y=$fyv"
        Click-StripRow

        # N2
        $pat = 'button label="Make last item Fill" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
        $r = Size-Visible { $l = Last-Line $pat; if ($l -and $l -match $pat) { @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] } } }
        if ($null -eq $r) { throw "INFRA -- no Make last item Fill button" }
        Click-Field -Hwnd $script:ctx.Hwnd -Rect $r
        Sync-Editor -Hwnd $script:ctx.Hwnd
        $c = Last-SizeCard
        $j = Save-And-Read $path
        $results += Report ((Headlines-Width $j) -eq "-" -and $c.Free -eq 0) "N2 Make last item Fill: width=$(Headlines-Width $j) free=$($c.Free)"
        $results += Report (-not (Left-Caption).Contains("free")) "N2 left list: '$(Left-Caption)'"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Headlines-Width $j) -eq "600") "N2 Undo: width=$(Headlines-Width $j)"

        # N3
        Click-Row "headlines"
        Click-Kind "WidthKind" "Fill" "headlines"
        $c = Last-SizeCard
        $j = Save-And-Read $path
        $results += Report ((Headlines-Width $j) -eq "-" -and $c.Free -eq 0) "N3 Fill segment: width=$(Headlines-Width $j) free=$($c.Free)"
    }
    finally { Stop-Editor -Ctx $script:ctx }

    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Dashboard"
    $script:ctx = Boot-ShippedSize "Dashboard" $data
    try {
        Sync-Editor -Hwnd $script:ctx.Hwnd
        $results += Report ((Row-Size "headlines") -eq "64 tall" -and (Row-Size "Container · Across") -eq "Fill" -and (Row-Size "weather") -eq "Fill") `
            "L1 left list: headlines '$(Row-Size 'headlines')', container '$(Row-Size 'Container · Across')', weather '$(Row-Size 'weather')'"
        Click-Row "weather"
        Click-Kind "WidthKind" "Fixed" "weather"
        Type-Size "SizeW" "200" "weather"
        $results += Report ((Row-Size "weather") -eq "200") "L2 weather row: '$(Row-Size 'weather')'"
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
