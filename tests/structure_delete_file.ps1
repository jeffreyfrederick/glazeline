# ──────────────────────────────────────────────────────────────────────
# structure_delete_file.ps1 -- Delete leaves nothing behind: after deleting any item of the
# three shipped layouts and saving, the file has no trace of it or of anything it held, and
# one Undo brings it all back. No prompt, even for a container with zones in it.
# Works on a fresh copy of assets.
#
# For every zone, container and widget of each layout, one at a time:
#   D1 select it in the left list, Delete (no prompt), Save: no zone it held is named
#      anywhere in the file (strip items, the zones list, effects.regions,
#      animation_overrides); a widget leaves no item and no effects.regions / transitions
#      entry of its own
#   D2 one Undo, Save: the file is exactly what it was before the delete
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "structure_delete_file"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR

function Json($o) { return ($o | ConvertTo-Json -Compress -Depth 30) }
function Widget-Traces($j, [string]$w) {
    $hits = @()
    if ((Flat-Items $j.strip.items) -contains "widget:$w") { $hits += "strip" }
    if ($j.effects -and $j.effects.regions -and ($j.effects.regions.PSObject.Properties.Name -contains $w)) { $hits += "effects.regions" }
    if ($j.effects -and $j.effects.transitions) {
        foreach ($k in $j.effects.transitions.PSObject.Properties.Name) { if ($k -match $w) { $hits += "transitions.$k" } }
    }
    return $hits
}

try {
    foreach ($name in $SHIPPED) {
        Write-Host "-- $name"
        $data = New-AssetsCopy -Name $scenarioName
        $path = Profile-Path $data $name
        $script:ctx = Boot-Shipped $name $data
        try {
            $j0 = Save-And-Read $path
            $before = Json $j0
            $flat = @(Flat-Items $j0.strip.items)
            # What to delete: each zone, each container (with the zones in it), each widget.
            $targets = @()
            foreach ($t in $flat) {
                if ($t -like "zone:*")   { $z = $t.Substring(5); $targets += @{ Row = $z; Zones = @($z); Widget = $null } }
                if ($t -like "widget:*") { $w = $t.Substring(7); $targets += @{ Row = (Get-Culture).TextInfo.ToTitleCase($w); Zones = @(); Widget = $w } }
            }
            for ($i = 0; $i -lt $flat.Count; ++$i) {
                if (-not $flat[$i].StartsWith("[")) { continue }
                $held = @(); $depth = 0
                for ($k = $i + 1; $k -lt $flat.Count; ++$k) {
                    if ($flat[$k] -eq "]") { if ($depth -eq 0) { break }; --$depth; continue }
                    if ($flat[$k].StartsWith("[")) { ++$depth }
                    if ($flat[$k] -like "zone:*") { $held += $flat[$k].Substring(5) }
                }
                $dir = $flat[$i].Substring(1)
                $targets += @{ Row = "Container · " + (Get-Culture).TextInfo.ToTitleCase($dir); Zones = $held; Widget = $null }
            }
            foreach ($t in $targets) {
                Click-Row $t.Row
                Post-Command $CMD_DELETE
                $j = Save-And-Read $path
                $left = @()
                foreach ($z in $t.Zones) { foreach ($h in (File-Mentions $j $z)) { $left += "${z}:$h" } }
                if ($t.Widget) { foreach ($h in (Widget-Traces $j $t.Widget)) { $left += "$($t.Widget):$h" } }
                $results += Report ($left.Count -eq 0 -and (Json $j) -ne $before) `
                    "[$name] D1 delete '$($t.Row)': strip '$(Strip-Flat $j)'$(if ($left.Count) { ', left: ' + ($left -join ' ') })"
                Post-Command $CMD_UNDO
                $j = Save-And-Read $path
                $results += Report ((Json $j) -eq $before) "[$name] D2 Undo '$($t.Row)': '$(Strip-Flat $j)'"
            }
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
