# ──────────────────────────────────────────────────────────────────────
# structure_add_placement.ps1 -- where Add puts a new item (picture 23), in all three
# shipped layouts, and that Add never wraps anything in a new container.
#
# Each layout runs on a fresh copy of assets (tests\_runs\structure_add_placement_data). For
# each case the editor adds through the left panel's Add buttons, saves, and the saved
# strip is read back as a flat list; Undo puts the layout back before the next case.
#   P1 a container selected (Dashboard's top container; the strip itself in the tickers,
#      and in Dashboard too): the new zone is the container's last item
#   P2 a zone selected (headlines): the new zone comes right after it, in the same container
#   P3 a widget selected: right after it -- for the clock at the strip's end, the new zone is
#      the last item before the clock; for the brand at the start, the first item after it.
#      Dashboard has no widget, so it adds the clock first.
#   W1 never wraps: each Add zone above leaves the number of containers as it was
#   W2 Add container with a zone selected adds exactly one container, right after the zone,
#      and with a container selected exactly one, as its last item
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "structure_add_placement"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_HOVER_TRACE = "1"   # the add-zone line names the new zone

# The items of the container that opens at flat index $open (its "[..." token), as tokens
# at that level only (a nested container shows as its "[..." token).
function Level-Items([string[]]$flat, [int]$open) {
    $out = @(); $depth = 0
    for ($i = $open + 1; $i -lt $flat.Count; ++$i) {
        $t = $flat[$i]
        if ($t -eq "]") { if ($depth -eq 0) { break }; --$depth; continue }
        if ($depth -eq 0) { $out += $t }
        if ($t -match '^\[') { ++$depth }
    }
    return ,$out
}

# One Add zone case: select, Add, save; returns the flat list and the new zone's id.
function Add-ZoneCase([scriptblock]$select, [string]$path) {
    & $select
    Click-Add "Zone"
    $id = Last-AddedZone
    $j = Save-And-Read $path
    return @{ Flat = @(Flat-Items $j.strip.items); Id = $id; Containers = (Count-Containers $j) }
}
function Undo-To([string]$path, [string]$expect) {
    Post-Command $CMD_UNDO
    $j = Save-And-Read $path
    return (Strip-Flat $j) -eq $expect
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
            $baseContainers = Count-Containers $j0
            Write-Host "     strip: $base"

            # P1 -- the strip selected: the new zone is the strip's last item (before a widget
            # that ends it).
            $c = Add-ZoneCase { Click-StripRow } $path
            $flat = $c.Flat
            $idx = [array]::IndexOf($flat, "zone:$($c.Id)")
            $endsWithClock = $base -match 'widget:clock$'
            $expectIdx = $(if ($endsWithClock) { $flat.Count - 2 } else { $flat.Count - 1 })
            $results += Report ($idx -eq $expectIdx -and $idx -ge 0) "[$name] P1 strip selected: '$($c.Id)' at $idx of '$($flat -join ' ')'"
            $results += Report ($c.Containers -eq $baseContainers) "[$name] W1 strip selected: $($c.Containers) containers (was $baseContainers)"
            $results += Report (Undo-To $path $base) "[$name] P1 Undo"

            # P1 -- a nested container selected (Dashboard): its last item.
            if ($name -eq "Dashboard") {
                $c = Add-ZoneCase { Click-Row "Container · Across" } $path
                $open = [array]::IndexOf($c.Flat, "[across")
                $lvl = Level-Items $c.Flat $open
                $results += Report ($lvl.Count -gt 0 -and $lvl[-1] -eq "zone:$($c.Id)") "[$name] P1 container selected: its items are '$($lvl -join ' ')'"
                $results += Report ($c.Containers -eq $baseContainers) "[$name] W1 container selected: $($c.Containers) containers"
                $results += Report (Undo-To $path $base) "[$name] P1 container Undo"
            }

            # P2 -- a zone selected: right after it.
            $c = Add-ZoneCase { Click-Row "headlines" } $path
            $i = [array]::IndexOf($c.Flat, "zone:headlines")
            $results += Report ($i -ge 0 -and $c.Flat[$i + 1] -eq "zone:$($c.Id)") "[$name] P2 zone selected: '$($c.Flat -join ' ')'"
            $results += Report ($c.Containers -eq $baseContainers) "[$name] W1 zone selected: $($c.Containers) containers"
            $results += Report (Undo-To $path $base) "[$name] P2 Undo"

            # P3 -- a widget selected.
            $widget = $(if ($base -match 'widget:brand') { "Brand" } elseif ($base -match 'widget:clock') { "Clock" } else { $null })
            $baseW = $base; $containersW = $baseContainers
            if ($null -eq $widget) {
                Click-StripRow
                Click-Add "Clock"
                $jw = Save-And-Read $path
                $baseW = Strip-Flat $jw; $containersW = Count-Containers $jw
                $widget = "Clock"
                Write-Host "     with the clock: $baseW"
            }
            $c = Add-ZoneCase { Click-Row $widget } $path
            $w = [array]::IndexOf($c.Flat, "widget:$($widget.ToLower())")
            $ok = $(if ($widget -eq "Brand") { $c.Flat[$w + 1] -eq "zone:$($c.Id)" } else { $w -gt 0 -and $c.Flat[$w - 1] -eq "zone:$($c.Id)" })
            if (-not $ok -and $widget -eq "Clock") {
                # The clock ends the strip; the new zone may close a group just before it.
                $k = $w - 1; while ($k -ge 0 -and $c.Flat[$k] -eq "]") { --$k }
                $ok = $k -ge 0 -and $c.Flat[$k] -eq "zone:$($c.Id)"
            }
            $results += Report $ok "[$name] P3 $widget selected: '$($c.Flat -join ' ')'"
            $results += Report ($c.Containers -eq $containersW) "[$name] W1 $widget selected: $($c.Containers) containers (was $containersW)"
            $results += Report (Undo-To $path $baseW) "[$name] P3 Undo"
            if ($baseW -ne $base) { $results += Report (Undo-To $path $base) "[$name] P3 Undo the clock" }

            # W2 -- Add container: one container, right after the zone / inside the container.
            Click-Row "headlines"
            Click-Add "Container"
            $j = Save-And-Read $path
            $flat = @(Flat-Items $j.strip.items)
            $i = [array]::IndexOf($flat, "zone:headlines")
            $results += Report ((Count-Containers $j) -eq $baseContainers + 1 -and $flat[$i + 1] -match '^\[' -and $flat[$i + 2] -eq "]") `
                "[$name] W2 container after headlines: '$($flat -join ' ')'"
            # The new container is selected: Add container again puts one inside it.
            Click-Add "Container"
            $j = Save-And-Read $path
            $flat = @(Flat-Items $j.strip.items)
            $results += Report ((Count-Containers $j) -eq $baseContainers + 2 -and $flat[$i + 1] -match '^\[' -and $flat[$i + 2] -match '^\[' -and $flat[$i + 3] -eq "]" -and $flat[$i + 4] -eq "]") `
                "[$name] W2 container inside the selected one: '$($flat -join ' ')'"
            Post-Command $CMD_UNDO
            $results += Report (Undo-To $path $base) "[$name] W2 two Undos"
        }
        finally { Stop-Editor -Ctx $script:ctx }
    }
}
finally {
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    if ($null -ne $savedDataDir) { $env:GLAZELINE_DATA_DIR = $savedDataDir } else { Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue }
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) checks failed)"
exit 1
