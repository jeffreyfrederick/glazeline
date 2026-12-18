# ──────────────────────────────────────────────────────────────────────
# structure_clear_reload.ps1 -- Clear strip (Edit menu and the strip's own panel) empties
# the strip with no prompt; one Undo brings everything back; a cleared strip saves and
# reloads as an empty strip. Works on a fresh copy of assets, in all three shipped layouts.
#
#   C1 Clear strip (the Edit menu's command): no prompt; the left list shows just the Strip
#      row and "The strip is empty."; the canvas shows the invitation (empty-hint kind=strip)
#   C2 Save: the strip has no items, the zones list is empty, no effects.regions,
#      transitions or animation_overrides are left
#   C3 one Undo, Save: the file is the strip it was (same items, zones, region keys)
#   C4 Clear strip again with the strip panel's button, Save, close, open again: the strip
#      loads empty (only the Strip row, the invitation shows)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "structure_clear_reload"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR

function Region-Keys($j) {
    if (-not $j.effects -or -not $j.effects.regions) { return "" }
    return (@($j.effects.regions.PSObject.Properties.Name) | Sort-Object) -join ","
}
function Zone-Ids($j) { return (@($j.zones) | Where-Object { $_ } | ForEach-Object { $_.id }) -join "," }
function Left-Rows {
    # The newest block of left-row lines (one per row, written together on any change).
    $lines = @(Get-Content $script:tracePath -Encoding UTF8 | Where-Object { $_ -match 'left-row group=' })
    if ($lines.Count -eq 0) { return @() }
    $rows = @(); $seen = @{}
    for ($i = $lines.Count - 1; $i -ge 0; --$i) {
        if ($lines[$i] -match 'group=(\w+) name="([^"]*)"') {
            $rows = ,$Matches[2] + $rows
            if ($Matches[1] -eq "strip") { break }
        }
    }
    return ,$rows
}
function Empty-Strip-Shown {
    $hint = Last-Line 'empty-hint (kind=strip|none)'
    return (Left-Rows).Count -eq 1 -and $hint -match 'kind=strip'
}

try {
    foreach ($name in $SHIPPED) {
        Write-Host "-- $name"
        $data = New-AssetsCopy -Name $scenarioName
        $path = Profile-Path $data $name
        $script:ctx = Boot-Shipped $name $data
        try {
            $j0 = Save-And-Read $path
            $base = Strip-Flat $j0
            $popups = @(Get-Content $script:tracePath -Encoding UTF8 | Where-Object { $_ -match 'popup: ShowPopup|\[modal\]' }).Count
            Post-Command $CMD_CLEAR_STRIP
            $popups2 = @(Get-Content $script:tracePath -Encoding UTF8 | Where-Object { $_ -match 'popup: ShowPopup|\[modal\]' }).Count
            $results += Report ((Empty-Strip-Shown) -and $popups2 -eq $popups) "[$name] C1 cleared: rows '$((Left-Rows) -join ' | ')', no prompt"
            $j = Save-And-Read $path
            $empty = (@($j.strip.items).Count -eq 0 -or ($j.strip.items.Count -eq 0)) -and (Zone-Ids $j) -eq "" -and (Region-Keys $j) -eq "" -and
                     (-not $j.effects -or -not $j.effects.transitions) -and
                     (-not $j.animation_overrides -or @($j.animation_overrides.PSObject.Properties).Count -eq 0)
            $results += Report $empty "[$name] C2 saved: items '$(Strip-Flat $j)', zones '$(Zone-Ids $j)', regions '$(Region-Keys $j)'"
            Post-Command $CMD_UNDO
            $j = Save-And-Read $path
            $results += Report ((Strip-Flat $j) -eq $base -and (Zone-Ids $j) -eq (Zone-Ids $j0) -and (Region-Keys $j) -eq (Region-Keys $j0)) `
                "[$name] C3 one Undo: '$(Strip-Flat $j)', regions '$(Region-Keys $j)'"

            # C4 -- the strip panel's button.
            Click-StripRow
            $b = $null
            for ($t = 0; $t -lt 60 -and $null -eq $b; ++$t) {
                $l = Last-Line 'inspector-button label="Clear strip" x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
                if ($l -and $l -match 'x=(\d+) y=(\d+) w=(\d+) h=(\d+)') { $b = @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] } }
                else { Start-Sleep -Milliseconds 50 }   # poll interval
            }
            if ($null -eq $b) { throw "INFRA -- no Clear strip button" }
            Click-At -Hwnd $script:ctx.Hwnd -X ($b.X + [int]($b.W / 2)) -Y ($b.Y + [int]($b.H / 2))
            Sync-Editor -Hwnd $script:ctx.Hwnd
            $results += Report (Empty-Strip-Shown) "[$name] C4a cleared from the strip panel"
            $null = Save-And-Read $path
        }
        finally { Stop-Editor -Ctx $script:ctx }
        $script:ctx = Boot-Shipped $name $data
        try {
            $results += Report (Empty-Strip-Shown) "[$name] C4b reloaded empty: rows '$((Left-Rows) -join ' | ')'"
        }
        finally { Stop-Editor -Ctx $script:ctx }
    }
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
