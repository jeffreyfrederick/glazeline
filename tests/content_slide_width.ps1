# ──────────────────────────────────────────────────────────────────────
# content_slide_width.ps1 -- the quiet note under the strip preview when a still slide is
# wider than its zone ("This slide is wider than its zone.").
#
# PROFILE: Profile 3 (zones main and alerts). alerts is 192 wide with one still slide
# (PARITY); main holds one long scrolling slide. Real default view: -AutoFit -NoOverlay. The
# test's own copy of the data is used (tests\fixtures\data); content.gzl and content.gzl.bak
# are restored at the end.
#
# The widths come from "[content] slide-width <zone> slide=g.s slide-wide=0|1 slide-w=W
# zone-w=Z": W is the slide's measured width as the renderer lays a still slide out, Z the
# zone's width as drawn on the strip.
#
#   V1 = Content mode opens on alerts; the short still slide (PARITY) fits: no note
#   V2 = typing until the text is wider than the zone shows the note
#   V3 = the preview card grows by one line for the note (the items card moves down)
#   V4 = undo until the text fits again removes the note, and the card shrinks back
#   V5 = a scrolling slide wider than its zone (main) never shows the note
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "content_slide_width"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$contentPath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\content.gzl"))
$bakPath      = "$contentPath.bak"
$results = @()
$VK_ESCAPE = 0x1B
$VK_TAB    = 0x09
$VK_RETURN = 0x0D
$kWideText = " WWWWWWWWWWWW"   # wide capitals: well past 192 at the zone's font size
$kNoteStep = 24                # one caption line (s16) plus the card's gap (s8)
$kMaxUndo  = 30

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Last-Trace([string]$pattern) {
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pattern) { $m = $Matches.Clone() } }
    return $m
}
function Count-Trace([string]$pattern) {
    return @(Get-Content $tracePath | Where-Object { $_ -match $pattern }).Count
}
function Click-Bar($ctx, [string]$label) {
    $m = Last-Trace ('\[editor\] bar-rect label="' + $label + '" live=1 x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)')
    if ($null -eq $m) { return $false }
    Click-At -Hwnd $ctx.Hwnd -X ([int]$m[1] + [int]([int]$m[3] / 2)) -Y ([int]$m[2] + [int]([int]$m[4] / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    return $true
}
# The newest slide-width line for a zone: @{Wide; SlideW; ZoneW; Text}, or $null.
function Slide-Width([string]$zone) {
    $m = Last-Trace ('\[content\] slide-width ' + $zone + ' slide=\S+ slide-wide=(\d) slide-w=([\d.]+) zone-w=([\d.]+)')
    if ($null -eq $m) { return $null }
    return [pscustomobject]@{ Wide = [int]$m[1]; SlideW = [double]$m[2]; ZoneW = [double]$m[3]; Text = $m[0] }
}
function Has-Note {
    $m = Last-Trace '\[content\] hosted (.*)'
    return ($null -ne $m) -and ($m[1] -match '(^| )strip-warn=')
}
# How far below the strip the first item sits; scrolling the column does not change it.
function Chip0-Below {
    $c = Get-HostedPoint -TracePath $tracePath -Name "chip0"
    $s = Get-HostedPoint -TracePath $tracePath -Name "strip"
    if ($null -eq $c -or $null -eq $s) { return -1 }
    return $c.Y - $s.Y
}
function Describe($w) { if ($null -eq $w) { "no slide-width line" } else { $w.Text } }

$contentBackup = [System.IO.File]::ReadAllBytes($contentPath)
$bakBackup = if (Test-Path $bakPath) { [System.IO.File]::ReadAllBytes($bakPath) } else { $null }
$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath -WindowW 1600 -WindowH 1000 -AutoFit -NoOverlay
try {

    # V1: nothing selected, then Content (alerts, the still PARITY slide)
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Click-EditorMode -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Content"
    $mode = Get-EditorMode -TracePath $tracePath
    $w = Slide-Width "alerts"
    $chipFits = Chip0-Below
    $results += Report ($null -ne $mode -and $mode.Mode -eq "Content" -and $mode.Zone -eq "alerts" -and
                        $null -ne $w -and $w.Wide -eq 0 -and $w.SlideW -gt 0 -and $w.SlideW -le $w.ZoneW -and
                        -not (Has-Note)) ("V1: short still slide, no note ({0})" -f (Describe $w))

    # V2: type until it is wider than the zone
    Type-IntoFirstItem -Hwnd $ctx.Hwnd -TracePath $tracePath -Text $kWideText
    $w = Slide-Width "alerts"
    $results += Report ($null -ne $w -and $w.Wide -eq 1 -and $w.SlideW -gt $w.ZoneW -and (Has-Note)) `
                       ("V2: wider than the zone, note shown ({0})" -f (Describe $w))

    # V3: the preview card hugs the extra line
    $chipWide = Chip0-Below
    $results += Report ($chipFits -gt 0 -and $chipWide -eq $chipFits + $kNoteStep) `
                       ("V3: items card moved {0} (expected {1})" -f ($chipWide - $chipFits), $kNoteStep)

    # V4: undo until the note goes
    for ($i = 0; $i -lt $kMaxUndo; $i++) {
        $w = Slide-Width "alerts"
        if ($null -ne $w -and $w.Wide -eq 0) { break }
        if (-not (Click-Bar $ctx "Undo")) { break }
    }
    $w = Slide-Width "alerts"
    $results += Report ($null -ne $w -and $w.Wide -eq 0 -and $w.SlideW -le $w.ZoneW -and -not (Has-Note) -and
                        (Chip0-Below) -eq $chipFits) ("V4: undo removes the note ({0})" -f (Describe $w))

    # V5: the scrolling slide in main is wider than its zone but never gets the note
    $p = Get-HostedPoint -TracePath $tracePath -Name "zone:main"
    if ($null -eq $p) { throw "INFRA -- no zone:main in Content mode's layout" }
    Click-At -Hwnd $ctx.Hwnd -X $p.X -Y $p.Y
    Sync-Editor -Hwnd $ctx.Hwnd
    # The undo above may stop short of the saved text, so switching zones can ask to save:
    # Tab to Don't save and Enter.
    $mode = Get-EditorMode -TracePath $tracePath
    if ($mode.Zone -ne "main") {
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_TAB
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
        Sync-Editor -Hwnd $ctx.Hwnd
        $mode = Get-EditorMode -TracePath $tracePath
    }
    $w = Slide-Width "main"
    $results += Report ($mode.Zone -eq "main" -and $null -ne $w -and $w.Wide -eq 0 -and $w.SlideW -gt $w.ZoneW -and
                        -not (Has-Note) -and (Count-Trace '\[content\] slide-width main .*slide-wide=1') -eq 0) `
                       ("V5: scrolling slide, no note ({0})" -f (Describe $w))
}
finally {
    Stop-Editor -Ctx $ctx
    [System.IO.File]::WriteAllBytes($contentPath, $contentBackup)
    # The editor keeps content.gzl.bak read-only; lift that to restore it, then put it back.
    if ($null -ne $bakBackup) {
        if (Test-Path $bakPath) { (Get-Item -Force $bakPath).IsReadOnly = $false }
        [System.IO.File]::WriteAllBytes($bakPath, $bakBackup)
        (Get-Item -Force $bakPath).IsReadOnly = $true
    }
    elseif (Test-Path $bakPath) { (Get-Item -Force $bakPath).IsReadOnly = $false; Remove-Item $bakPath -Force }
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
