# ──────────────────────────────────────────────────────────────────────
# structure_move_labels.ps1 -- the tool row's move tools follow the selection's container:
# "Move up" / "Move down" in a Stacked one, "Move left" / "Move right" in an Across one.
# Works on a fresh copy of assets.
#
# Dashboard (a stacked strip whose first item is an across container):
#   L1 the across container selected (its parent, the strip, is stacked): the tools say
#      Move up / Move down, and no Move left / Move right is shown
#   L2 Move down moves it one place later in the strip (saved file), one Undo puts it back
#   L3 a zone inside the across container selected: Move left / Move right again
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "structure_move_labels"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR

# The move tools' labels as the tool row last drew them.
function Move-Labels {
    $back = Last-Line 'tool-rect label="Move (left|up)"'
    $fwd  = Last-Line 'tool-rect label="Move (right|down)"'
    $b = $(if ($back -match 'label="([^"]*)"') { $Matches[1] } else { "" })
    $f = $(if ($fwd -match 'label="([^"]*)"') { $Matches[1] } else { "" })
    return "$b / $f"
}

try {
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Dashboard"
    $script:ctx = Boot-Shipped "Dashboard" $data
    try {
        $j0 = Save-And-Read $path
        $base = Strip-Flat $j0
        if ($j0.strip.direction -ne "stacked") { throw "INFRA -- Dashboard's strip is not stacked" }

        Click-Row "Container · Across"
        $results += Report ((Move-Labels) -eq "Move up / Move down") "L1 container in the stacked strip: '$(Move-Labels)'"

        Click-ToolButton -Hwnd $script:ctx.Hwnd -TracePath $script:tracePath -Label "Move down"
        $j = Save-And-Read $path
        $items = @($j.strip.items)
        $results += Report ($items.Count -ge 2 -and $items[1].direction -eq "across" -and (Strip-Flat $j) -ne $base) `
            "L2 Move down: '$(Strip-Flat $j)'"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Strip-Flat $j) -eq $base) "L2 Undo: '$(Strip-Flat $j)'"

        $inner = @(Flat-Items @($j0.strip.items)[0].items | Where-Object { $_ -like "zone:*" })
        if ($inner.Count -eq 0) { throw "INFRA -- no zone in Dashboard's top container" }
        Click-Row ($inner[0] -replace '^zone:', '')
        $results += Report ((Move-Labels) -eq "Move left / Move right") "L3 zone in the across container: '$(Move-Labels)'"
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
