# ──────────────────────────────────────────────────────────────────────
# quick_bar.ps1 -- the quick bar above the selected zone (canvas, phase 2b).
#
# PROFILE: Profile 1 (zone "main" has content; the strip shows the brand). Real default
# view: -AutoFit -NoOverlay.
#
#   V1 = selecting "main" shows Edit content, Overlay, Shadow and Type, above the zone
#        (the bar never covers the zone), starting level with the zone's left edge as
#        shown: past the brand when the zone runs under it
#   V2 = Type reveals the Type card in the inspector, and the click is the bar's: the
#        selection does not change
#   V3 = Overlay reveals the Overlay card
#   V4 = Shadow reveals the Shadow card
#   V5 = Edit content switches to Content mode on "main" (then back to Design)
#   V6 = selecting the brand shows Replace logo, Edit text, Colors and Shadow
#   V7 = Escape (nothing selected) hides the bar: no pill takes a click
#   V8 = a second click on "main" selects the root: Add zone and Add container, and only those
#   V9 = Add zone adds a zone into the root (not saved)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "quick_bar"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$VK_ESCAPE = 0x1B

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
# Latest quickbar-rect line for a pill, or $null.
function Get-QuickPill([string]$label) {
    $pat = '\[editor\] quickbar-rect label="' + [regex]::Escape($label) + '" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pat) { $m = $Matches.Clone() } }
    if ($null -eq $m) { return $null }
    return [pscustomobject]@{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
}
# Labels of the last published set of pills (one trace block per change).
function Get-QuickLabels {
    $lines = @(Get-Content $tracePath | Where-Object { $_ -match '\[editor\] quickbar-rect label="([^"]*)"' })
    if ($lines.Count -eq 0) { return @() }
    # The last block ends at the last line; walk back while x keeps falling (pills run left to right).
    $labels = @(); $prevX = [int]::MaxValue
    for ($i = $lines.Count - 1; $i -ge 0; --$i) {
        if ($lines[$i] -notmatch 'label="([^"]*)" x=(-?\d+)') { break }
        $x = [int]$Matches[2]
        if ($x -ge $prevX) { break }
        $labels = @($Matches[1]) + $labels
        $prevX = $x
    }
    return $labels
}
function Click-Pill($ctx, $r) {
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Count-Trace([string]$pattern) {
    return @(Get-Content $tracePath | Where-Object { $_ -match $pattern }).Count
}
function Get-ChromeRect([string]$which) {
    $pat = "chrome-rect which=$which stored=(\d+) selected=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pat) { $m = $Matches.Clone() } }
    if ($null -eq $m) { return $null }
    return [pscustomobject]@{ Selected = [int]$m[2]; X = [int]$m[3]; Y = [int]$m[4];
                              W = [int]$m[5]; H = [int]$m[6] }
}

$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowW 1920 -WindowH 900 -AutoFit -NoOverlay
try {
    $zone = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "main"

    # V1
    $labels = Get-QuickLabels
    $results += Report (($labels -join ",") -eq "Edit content,Overlay,Shadow,Type") `
        ("V1a: pills '{0}'" -f ($labels -join ","))
    $type = Get-QuickPill "Type"
    $results += Report (($null -ne $type) -and ($type.Y + $type.H -le $zone.Y)) `
        ("V1b: bar above the zone (pill bottom {0}, zone top {1})" -f ($type.Y + $type.H), $zone.Y)
    # The zone's left edge as shown: past the brand (or clock) when it covers the zone's left.
    $shownLeft = $zone.X
    foreach ($which in @("brand", "clock")) {
        $c = Get-ChromeRect $which
        if ($null -eq $c -or $c.W -le 0) { continue }
        if ($c.Y -ge $zone.Y + $zone.H -or $c.Y + $c.H -le $zone.Y) { continue }
        if ($c.X -le $shownLeft -and $c.X + $c.W -gt $shownLeft -and $c.X + $c.W -lt $zone.X + $zone.W) {
            $shownLeft = $c.X + $c.W
        }
    }
    $edit = Get-QuickPill "Edit content"
    # The bar pads its pills s4 (4 px); allow a pixel either way for rounding.
    $barLeft = if ($null -ne $edit) { $edit.X - 4 } else { -1 }
    $results += Report ([Math]::Abs($barLeft - $shownLeft) -le 1) `
        ("V1c: bar starts at {0}, zone shows from {1} (zone x {2})" -f $barLeft, $shownLeft, $zone.X)

    # V2
    $tagsBefore = Count-Trace 'selection-tag text='
    Click-Pill $ctx (Get-QuickPill "Type")
    $results += Expect-Trace $tracePath '\[editor\] quickbar-action label="Type"' "V2a"
    $results += Expect-Trace $tracePath '\[inspector\] reveal key=typography' "V2b"
    $results += Report ((Count-Trace 'selection-tag text=') -eq $tagsBefore) "V2c: selection unchanged"

    # V3
    Click-Pill $ctx (Get-QuickPill "Overlay")
    $results += Expect-Trace $tracePath '\[inspector\] reveal key=effects\.overlay' "V3"

    # V4
    Click-Pill $ctx (Get-QuickPill "Shadow")
    $results += Expect-Trace $tracePath '\[inspector\] reveal key=effects\.shadow' "V4"

    # V5
    Click-Pill $ctx (Get-QuickPill "Edit content")
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath '\[editor\] mode=Content zone="main"' "V5"
    $design = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match '\[editor\] mode-rect label="Design" chosen=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') { $design = $Matches.Clone() }
    }
    if ($null -ne $design) {
        Click-At -Hwnd $ctx.Hwnd -X ([int]$design[1] + [int]([int]$design[3] / 2)) -Y ([int]$design[2] + [int]([int]$design[4] / 2))
        Sync-Editor -Hwnd $ctx.Hwnd
    }

    # V8: a second click on the same spot selects what is underneath: the root. Wait past
    # the double-click time first (a double click opens the content editor).
    Start-Sleep -Milliseconds 800   # double-click interval
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "main" | Out-Null
    $labels = Get-QuickLabels
    $results += Report (($labels -join ",") -eq "Add zone,Add container") ("V8: root pills '{0}'" -f ($labels -join ","))

    # V9
    $zonesBefore = @(Get-Content $tracePath | Where-Object { $_ -match 'zone-rect idx=\d+ zone="zone 1"' }).Count
    $add = Get-QuickPill "Add zone"
    if ($null -ne $add) { Click-Pill $ctx $add }
    $results += Expect-Trace $tracePath '\[editor\] quickbar-action label="Add zone"' "V9a"
    $zonesAfter = @(Get-Content $tracePath | Where-Object { $_ -match 'zone-rect idx=\d+ zone="zone 1"' }).Count
    $results += Report ($zonesAfter -gt $zonesBefore) "V9b: zone 1 on the canvas"

    # V6
    $brand = Get-ChromeRect "brand"
    if ($null -eq $brand -or $brand.W -le 0) { throw "V6 INFRA -- no brand on the strip" }
    Click-At -Hwnd $ctx.Hwnd -X ($brand.X + [int]($brand.W / 2)) -Y ($brand.Y + [int]($brand.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $labels = Get-QuickLabels
    $results += Report (($labels -join ",") -eq "Replace logo,Edit text,Colors,Shadow") ("V6: brand pills '{0}'" -f ($labels -join ","))

    # V7
    $logo = Get-QuickPill "Replace logo"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd
    $actionsBefore = Count-Trace 'quickbar-action'
    if ($null -ne $logo) { Click-Pill $ctx $logo }
    $results += Report ((Count-Trace 'quickbar-action') -eq $actionsBefore) "V7: no bar once nothing is selected"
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
