# ──────────────────────────────────────────────────────────────────────
# structure_new_zone_name.ps1 -- a new zone is named "zone N" (the next free number) and its
# Name field is focused with the name selected right after Add; focusing it is no undo step.
# Works on a fresh copy of assets (Ticker).
#
#   N1 Add zone: the zone is "zone 1" (id and name), the Name field (RoleId) has the focus
#      with the whole name selected
#   N2 one Undo (the Name field still focused) removes the zone: the saved strip is exactly
#      the one before the Add
#   N3 Add zone, type "sports", Enter: the saved zone is id "zone 1", name "sports"; one Undo
#      takes the rename back, a second the zone
#   N4 the next free number counts names and ids already used: with "zone 1" renamed to
#      "sports" (its id still "zone 1"), Add gives "zone 2"; a zone named "zone 3" makes the
#      Add after it skip to "zone 4"
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "structure_new_zone_name"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_HOVER_TRACE = "1"   # the add-zone line names the new zone
$VK_RETURN = 0x0D; $VK_ESCAPE = 0x1B

function Zone-Of($j, [string]$id) { return @($j.zones) | Where-Object { $_ -and $_.id -eq $id } | Select-Object -First 1 }
# The newest name-ready line: @{Zone; Name; Anchor; Caret}.
function Name-Ready {
    $l = Last-Line 'name-ready zone="([^"]*)" name="([^"]*)" anchor=(\d+) caret=(\d+)'
    if (-not $l -or $l -notmatch 'name-ready zone="([^"]*)" name="([^"]*)" anchor=(\d+) caret=(\d+)') { return $null }
    return @{ Zone = $Matches[1]; Name = $Matches[2]; Anchor = [int]$Matches[3]; Caret = [int]$Matches[4] }
}
function Add-Zone { Click-StripRow; Click-Add "Zone"; return (Last-AddedZone) }
function Rename-Focused([string]$text) {
    Type-Text -Hwnd $script:ctx.Hwnd -Text $text
    Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $script:ctx.Hwnd
}

try {
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Ticker"
    $script:ctx = Boot-Shipped "Ticker" $data
    try {
        $j0 = Save-And-Read $path
        $base = Strip-Flat $j0

        # N1
        $id = Add-Zone
        $nr = Name-Ready
        $focus = Last-Line 'focus-enter field=RoleId profile=\d+ zone="([^"]*)"'
        $ok = $id -eq "zone 1" -and $null -ne $nr -and $nr.Zone -eq "zone 1" -and $nr.Name -eq "zone 1" -and
              $nr.Anchor -eq 0 -and $nr.Caret -eq 6 -and $focus -match 'zone="zone 1"'
        $results += Report $ok "N1 Add zone: id '$id', Name field '$($nr.Name)' anchor=$($nr.Anchor) caret=$($nr.Caret)"

        # N2: Undo with the Name field still focused (a save would end the edit first).
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Strip-Flat $j) -eq $base -and $null -eq (Zone-Of $j "zone 1")) "N2 one Undo: '$(Strip-Flat $j)'"

        # N3
        $id = Add-Zone
        Rename-Focused "sports"
        $j = Save-And-Read $path
        $z = Zone-Of $j "zone 1"
        $results += Report ($id -eq "zone 1" -and $null -ne $z -and $z.role -eq "sports" -and (Flat-Items $j.strip.items) -contains "zone:zone 1") `
            "N3 typed over the name: id '$($z.id)' role '$($z.role)'"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $z = Zone-Of $j "zone 1"
        $results += Report ($null -ne $z -and $z.role -eq "zone 1") "N3 first Undo: the name back to '$($z.role)'"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Strip-Flat $j) -eq $base) "N3 second Undo: '$(Strip-Flat $j)'"

        # N4
        $null = Add-Zone
        Rename-Focused "sports"
        $id2 = Add-Zone
        Rename-Focused "zone 3"
        $id3 = Add-Zone
        Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_ESCAPE
        Sync-Editor -Hwnd $script:ctx.Hwnd
        $results += Report ($id2 -eq "zone 2" -and $id3 -eq "zone 4") "N4 next free numbers: '$id2' after 'sports' (id 'zone 1'), '$id3' after a zone named 'zone 3'"
    }
    finally { Stop-Editor -Ctx $script:ctx }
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
