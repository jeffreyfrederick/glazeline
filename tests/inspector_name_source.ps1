# ──────────────────────────────────────────────────────────────────────
# inspector_name_source.ps1 -- panel title, NAME card, Developer view, source card
# (2c step 7).
#
# PROFILE: Profile 1 (a column: main, footer).
#
#   V1 = nothing selected: the title says "No zone selected."
#   V2 = the root's title is "Strip", kind "Column"
#   V3 = main's title is "main", kind "Zone"; Name (RoleId) shows, ID (ZoneId) does not
#   V4 = Copy puts main's layout JSON on the clipboard; it parses, and names main
#   V5 = the tool row's Developer view switch turns it on, and ID shows
#   V6 = the source card closes from its header, and settings.json remembers it (cards_open)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "inspector_name_source"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-Rect([string]$pattern) {
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pattern) { $m = $Matches.Clone() } }
    if ($null -eq $m) { return $null }
    return @{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
}

$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowH 1200
try {
    $results += Expect-Trace $tracePath 'title name="No zone selected\." kind=""' "V1"

    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → root container
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'title name="Strip" kind="Stacked"' "V2"

    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → main
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'title name="main" kind="Zone"' "V3a"
    $results += Expect-Trace $tracePath 'field-rect field=RoleId profile=\d+ zone="main"' "V3b"
    $results += Refute-Trace $tracePath 'field-rect field=ZoneId profile=\d+ zone="main"' "V3c"

    # V4: Copy.
    $copy = Get-Rect 'inspector-button label="Copy" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    if ($null -eq $copy) { throw "Copy button never traced" }
    Scroll-Wheel -Hwnd $ctx.Hwnd -X ($copy.X) -Y 400 -Notches -40   # the source card is last
    $copy = Get-Rect 'inspector-button label="Copy" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'

    $userClip = Save-UserClipboard
    try {
        Set-Clipboard -Value "x"
        Click-Field -Hwnd $ctx.Hwnd -Rect $copy
        Sync-Editor -Hwnd $ctx.Hwnd
        $clip = (Get-Clipboard -Raw)
    } finally { Restore-UserClipboard $userClip }
    $results += Expect-Trace $tracePath 'source-copy chars=[1-9]\d* ok=1' "V4a"
    $parsed = $null
    try { $parsed = $clip | ConvertFrom-Json } catch { }
    $ok = ($null -ne $parsed) -and ($parsed.layout.zone -eq "main") -and ($parsed.zones[0].role -eq "main" -or $parsed.zones[0].id -eq "main")
    $results += Report $ok "V4b: clipboard JSON parses and names main"

    # V5: Developer view switch in the tool row.
    $dv = Get-Rect 'tool-rect label="Developer view" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    if ($null -eq $dv) { throw "Developer view toggle never traced" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $dv
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'developer-view on=1' "V5a"
    $results += Expect-Trace $tracePath 'field-rect field=ZoneId profile=\d+ zone="main"' "V5b"

    # V6: close the source card (scroll the inspector to its bottom first).
    $hs = Get-HeaderRect -TracePath $tracePath -Key "source"
    Scroll-Wheel -Hwnd $ctx.Hwnd -X ($hs.X + 40) -Y 400 -Notches -40
    $hs = Get-HeaderRect -TracePath $tracePath -Key "source"
    if ($null -eq $hs) { throw "source header never traced" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $hs
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'header-rect key=source collapsed=1' "V6a"
    $settings = Get-Content (Join-Path $PSScriptRoot "fixtures\data\settings.json") -Raw
    $results += Report ($settings -match '"cards_open":\s*\{[^}]*"source":\s*false') "V6b: settings.json keeps the source card closed"
}
finally { Stop-Editor -Ctx $ctx }

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
Write-Output "  See trace at: $tracePath"
exit 1
