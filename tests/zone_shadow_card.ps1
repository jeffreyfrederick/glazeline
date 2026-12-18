# ──────────────────────────────────────────────────────────────────────
# zone_shadow_card.ps1 -- the zone Shadow card says plainly which edge casts the fade and
# onto what, the side control reads "Cast from: Left edge / Right edge", and the closed
# card's summary names the edge.
#
# Works on a temporary copy of tests/fixtures/data; nothing is saved. Layout: Profile 1,
# zone main (no shadow in the file).
#
#   V1  off: summary "Off", caption "A dark fade cast from one edge of this zone onto what
#       is beside it."
#   V2  the switch turns it on: summary "Right edge · 12 px · 95%", caption "A dark fade
#       cast from this zone's right edge onto what is beside it."
#   V3  the side choices are "Left edge" (not chosen) and "Right edge" (chosen)
#   V4  "Left edge": summary "Left edge · 12 px · 95%", caption names the left edge
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "zone_shadow_card"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$profileName = "Profile 1"

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Last-CardText([string]$key) {
    $last = $null
    $pat = 'card-text key=' + [regex]::Escape($key) + ' summary="([^"]*)" caption="([^"]*)"'
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $pat) { $last = [pscustomobject]@{ Summary = $Matches[1]; Caption = $Matches[2] } }
    }
    return $last
}

Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
$ctx = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowH 1400
try {
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' -> root container
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' -> main
    Sync-Editor -Hwnd $ctx.Hwnd

    # V1
    $t = Last-CardText "effects.shadow"
    $results += Report (($null -ne $t) -and $t.Summary -eq "Off") "V1a: summary '$($t.Summary)'"
    $results += Report (($null -ne $t) -and $t.Caption -eq "A dark fade cast from one edge of this zone onto what is beside it.") "V1b: caption '$($t.Caption)'"

    # V2
    $sw = Get-FieldRect -TracePath $tracePath -FieldId "ShadowEnabled" -Zone "main"
    if ($null -eq $sw) { throw "INFRA -- no Shadow switch" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $sw
    Sync-Editor -Hwnd $ctx.Hwnd
    $t = Last-CardText "effects.shadow"
    $results += Report ($t.Summary -eq "Right edge · 12 px · 95%") "V2a: summary '$($t.Summary)'"
    $results += Report ($t.Caption -eq "A dark fade cast from this zone's right edge onto what is beside it.") "V2b: caption '$($t.Caption)'"

    # V3
    $l = Get-SegmentRect -TracePath $tracePath -FieldId "ShadowSide" -Choice "Left edge" -Zone "main"
    $r = Get-SegmentRect -TracePath $tracePath -FieldId "ShadowSide" -Choice "Right edge" -Zone "main"
    $results += Report (($null -ne $l) -and $l.Chosen -eq 0) "V3a: 'Left edge' choice, not chosen"
    $results += Report (($null -ne $r) -and $r.Chosen -eq 1) "V3b: 'Right edge' choice, chosen"
    $results += Refute-Trace $tracePath 'segment-rect field=ShadowSide choice="(Left|Right)"' "V3c"

    # V4
    Click-Field -Hwnd $ctx.Hwnd -Rect $l
    Sync-Editor -Hwnd $ctx.Hwnd
    $t = Last-CardText "effects.shadow"
    $results += Report ($t.Summary -eq "Left edge · 12 px · 95%") "V4a: summary '$($t.Summary)'"
    $results += Report ($t.Caption -eq "A dark fade cast from this zone's left edge onto what is beside it.") "V4b: caption '$($t.Caption)'"
}
finally {
    Stop-Editor -Ctx $ctx
    if ($null -ne $savedDataDir) { $env:GLAZELINE_DATA_DIR = $savedDataDir }
    else { Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue }
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
Write-Output "  See trace at: $tracePath"
exit 1
