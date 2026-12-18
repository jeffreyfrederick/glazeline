# ──────────────────────────────────────────────────────────────────────
# structure_flip_undo.ps1 -- a container's direction flips between Across and Stacked at
# any time, as one Undo step, and Gap and Padding take a quick value or a typed number
# (picture 22). Works on a fresh copy of assets.
#
# Dashboard, its top container (across):
#   F1 Direction Stacked: saved as "direction": "stacked", the zones still in it, in order
#   F2 one Undo: saved as across again, exactly the strip it was
#   F3 Gap quick value 8: saved "gap": 8; Undo: back to 4
#   F4 Padding typed 12 (Enter): saved "padding": 12; Undo: no padding again
# Dashboard, the strip (stacked):
#   F5 Direction Across: saved "direction": "across"; Undo: stacked again
# Ticker (brand and clock on an across strip):
#   F6 Direction Stacked on the strip is refused while the brand or clock is on it (they
#      can only sit at the ends of an across strip for now): the status line says so, the
#      saved strip is exactly as it was, and no undo step was made
#   (Add Brand / Clock on a stacked strip turns it across with a note: widget_add_strip.)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "structure_flip_undo"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR
$VK_RETURN = 0x0D; $VK_END = 0x23; $VK_BACK = 0x08

function Click-Segment([string]$field, [string]$choice) {
    $r = $null
    for ($t = 0; $t -lt 60 -and $null -eq $r; ++$t) {
        $r = Get-SegmentRect -TracePath $script:tracePath -FieldId $field -Choice $choice
        if ($null -eq $r) { Start-Sleep -Milliseconds 50 }   # poll interval
    }
    if ($null -eq $r) { throw "INFRA -- no segment $field '$choice'" }
    Click-At -Hwnd $script:ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
function Top-Container($j) { return @($j.strip.items)[0] }

try {
    # ═══ Dashboard ═══
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Dashboard"
    $script:ctx = Boot-Shipped "Dashboard" $data
    try {
        $j0 = Save-And-Read $path
        $base = Strip-Flat $j0
        Click-Row "Container · Across"
        Click-Segment "ContainerDirection" "Stacked"
        $j = Save-And-Read $path
        $results += Report ((Top-Container $j).direction -eq "stacked" -and (Strip-Flat $j) -eq ($base -replace '^\[across', '[stacked')) `
            "F1 flipped to Stacked: '$(Strip-Flat $j)'"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Strip-Flat $j) -eq $base) "F2 one Undo: '$(Strip-Flat $j)'"

        Click-Row "Container · Across"
        Click-Segment "ContainerGapQuick" "8"
        $j = Save-And-Read $path
        $results += Report ((Top-Container $j).gap -eq 8) "F3 gap quick 8: gap=$((Top-Container $j).gap)"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Top-Container $j).gap -eq 4) "F3 Undo: gap=$((Top-Container $j).gap)"

        Click-Row "Container · Across"
        $f = $null
        for ($t = 0; $t -lt 60 -and $null -eq $f; ++$t) {
            $f = Get-FieldRect -TracePath $script:tracePath -FieldId "ContainerPadding"
            if ($null -eq $f) { Start-Sleep -Milliseconds 50 }   # poll interval
        }
        if ($null -eq $f) { throw "INFRA -- no ContainerPadding field" }
        Click-Field -Hwnd $script:ctx.Hwnd -Rect $f
        Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_END
        for ($k = 0; $k -lt 6; ++$k) { Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_BACK }
        Type-Text -Hwnd $script:ctx.Hwnd -Text "12"
        Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_RETURN
        Sync-Editor -Hwnd $script:ctx.Hwnd
        $j = Save-And-Read $path
        $results += Report ((Top-Container $j).padding -eq 12) "F4 padding typed 12: padding=$((Top-Container $j).padding)"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ($null -eq (Top-Container $j).padding -and (Strip-Flat $j) -eq $base) "F4 Undo: padding=$((Top-Container $j).padding)"

        Click-StripRow
        Click-Segment "ContainerDirection" "Across"
        $j = Save-And-Read $path
        $results += Report ($j.strip.direction -eq "across") "F5 strip flipped to Across: direction=$($j.strip.direction)"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ($j.strip.direction -eq "stacked" -and (Strip-Flat $j) -eq $base) "F5 Undo: direction=$($j.strip.direction)"
    }
    finally { Stop-Editor -Ctx $script:ctx }

    # ═══ Ticker ═══
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Ticker"
    $script:ctx = Boot-Shipped "Ticker" $data
    try {
        $j0 = Save-And-Read $path
        $base = Strip-Flat $j0
        $refusal = "The strip can't be stacked while the brand or clock is on it. For now they can only sit at its ends."
        Click-StripRow
        Click-Segment "ContainerDirection" "Stacked"
        $note = Last-Line 'status-note text="'
        $results += Report ($note -and $note.Contains("text=`"$refusal`"")) "F6 refused with a note: '$note'"
        $j = Save-And-Read $path
        $results += Report ((Strip-Flat $j) -eq $base -and $j.strip.direction -eq $j0.strip.direction) "F6 strip unchanged: '$(Strip-Flat $j)'"
        $results += Report ($null -ne (Last-Line 'container-direction refused reason=widgets')) "F6 refusal traced"
        # Nothing to undo: Undo after the refusal changes nothing either.
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Strip-Flat $j) -eq $base) "F6 no undo step: '$(Strip-Flat $j)'"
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
