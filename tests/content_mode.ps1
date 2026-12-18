# ──────────────────────────────────────────────────────────────────────
# content_mode.ps1 -- the top bar's mode switch and Content mode (phase 2d).
#
# PROFILE: Profile 3 (zones main and alerts; content.gzl has both). Real default view:
# -AutoFit -NoOverlay. The fixture content.gzl is restored at the end.
#
#   V1 = the switch shows Design chosen
#   V2 = Content: opens on the selected zone (main), its columns traced in the main window
#   V3 = Design with no changes closes at once
#   V4 = the top bar shows Design and Content only
#   V5 = Content with nothing selected opens the first zone with content (alerts, first on
#        the strip)
#   V6 = typing into an item marks the content changed
#   V7 = Design asks first; Escape (Cancel) stays in Content
#   V8 = Design, Don't save: back in Design and content.gzl unchanged
#   V9 = Content, type, Design, Save: content.gzl has the typed text
#   V11 = the left column lists both zones and the edited zone's slides
#   V12 = choosing another zone edits it
#   V13 = + Text adds an item; the top bar's Undo and Redo undo and redo it
#   V14 = + Add slide adds a slide; choosing a slide card selects it
#   V15 = Still sets the slide's mode; Copy puts the slide's markup on the clipboard
#   V16 = Pause holds the strip, Play lets it run, Restart starts the slide over
#   V17 = Duplicate and Delete on the selected item
#   V18 = Pulse sets a text item's effect
#   V19 = the top bar's Not saved pill saves content.gzl
#   V21 = a still slide hides Speed; Scrolling shows it again
#   V22 = the slide card's words skip badges and show values as {name}
#   V23 = a badge's Type can be changed
#   V24 = the status line shows the Content path (zone, slide, item)
#   V25 = a second save in one session saves without a warning
#   V20 = Open Motion in Design: back in Design with the zone's Motion card revealed
#   V10 = a double-click on a zone in Design enters Content mode with that zone
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "content_mode"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$contentPath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\content.gzl"))
$results = @()
$VK_RETURN = 0x0D
$VK_ESCAPE = 0x1B
$VK_TAB    = 0x09

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Count-Trace([string]$pattern) {
    return @(Get-Content $tracePath | Where-Object { $_ -match $pattern }).Count
}
function Last-Trace([string]$pattern) {
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pattern) { $m = $Matches.Clone() } }
    return $m
}
function Get-Mode([string]$label) {
    $m = Last-Trace ('\[editor\] mode-rect label="' + $label + '" chosen=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)')
    if ($null -eq $m) { return $null }
    return [pscustomobject]@{ Chosen = [int]$m[1]; X = [int]$m[2]; Y = [int]$m[3]; W = [int]$m[4]; H = [int]$m[5] }
}
function Click-Mode($ctx, [string]$label) {
    $r = Get-Mode $label
    if ($null -eq $r) { throw "INFRA -- no mode-rect for $label" }
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}
# Centre of one control from Content mode's latest layout line, e.g. "chip0" or "text".
function Hosted-Field([string]$name) {
    $m = Last-Trace ('\[content\] hosted .* ' + $name + '=(\S+)')
    if ($null -eq $m) { return $null }
    return $m[1]
}
# Whether the newest layout line has a control.
function Hosted-Has([string]$name) {
    $m = Last-Trace '\[content\] hosted (.*)'
    return ($null -ne $m) -and ($m[1] -match ('(^| )' + [regex]::Escape($name) + '='))
}
function Click-Panel($ctx, [string]$name) {
    $p = Get-PanelPoint $name
    if ($null -eq $p) { throw "INFRA -- no $name in Content mode's layout" }
    Click-At -Hwnd $ctx.Hwnd -X $p.X -Y $p.Y
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Chip-Count {
    $m = Last-Trace '\[content\] hosted (.*)'
    if ($null -eq $m) { return -1 }
    return ([regex]::Matches($m[1], '\bchip\d+=')).Count
}
function Click-Bar($ctx, [string]$label) {
    $m = Last-Trace ('\[editor\] bar-rect label="' + $label + '" live=1 x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)')
    if ($null -eq $m) { return $false }
    Click-At -Hwnd $ctx.Hwnd -X ([int]$m[1] + [int]([int]$m[3] / 2)) -Y ([int]$m[2] + [int]([int]$m[4] / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    return $true
}
function Get-PanelPoint([string]$name) {
    $m = Last-Trace ('\[content\] hosted .*\b' + $name + '=(-?\d+),(-?\d+)')
    if ($null -eq $m) { return $null }
    return [pscustomobject]@{ X = [int]$m[1]; Y = [int]$m[2] }
}
# Select the first item and type into its text.
function Type-IntoItem($ctx, [string]$text) {
    $chip = Get-PanelPoint "chip0"
    if ($null -eq $chip) { throw "INFRA -- no chip0 in the panel layout" }
    Click-At -Hwnd $ctx.Hwnd -X $chip.X -Y $chip.Y
    Sync-Editor -Hwnd $ctx.Hwnd
    $tf = Get-PanelPoint "text"
    if ($null -eq $tf) { throw "INFRA -- no text field after selecting chip0" }
    Click-At -Hwnd $ctx.Hwnd -X $tf.X -Y $tf.Y
    Sync-Editor -Hwnd $ctx.Hwnd
    Type-Text -Hwnd $ctx.Hwnd -Text $text
    Sync-Editor -Hwnd $ctx.Hwnd
}

$contentBackup = [System.IO.File]::ReadAllBytes($contentPath)
$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath -WindowW 1600 -WindowH 1000 -AutoFit -NoOverlay
try {
    # V1
    $d = Get-Mode "Design"; $c = Get-Mode "Content"
    $results += Report (($null -ne $d) -and $d.Chosen -eq 1 -and $c.Chosen -eq 0) "V1: Design chosen"

    # V2: select main, then Content
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "main" | Out-Null
    $layoutsBefore = Count-Trace '\[content\] hosted'
    Click-Mode $ctx "Content"
    $m = Last-Trace '\[editor\] mode=(\w+) zone="([^"]*)"'
    $strip = Get-PanelPoint "strip"
    $inMain = ($null -ne $strip) -and $strip.X -gt 0 -and $strip.Y -gt 0
    $results += Report (($null -ne $m) -and $m[1] -eq "Content" -and $m[2] -eq "main") ("V2a: mode=Content zone='{0}'" -f $(if ($m) { $m[2] } else { "" }))
    $results += Report (((Count-Trace '\[content\] hosted') -gt $layoutsBefore) -and $inMain) "V2b: columns drawn in the main window"
    $results += Report ((Get-Mode "Content").Chosen -eq 1) "V2c: Content chosen on the switch"

    # V3
    $designsBefore = Count-Trace '\[editor\] mode=Design'
    Click-Mode $ctx "Design"
    $results += Report ((Count-Trace '\[editor\] mode=Design') -eq $designsBefore + 1) "V3: Design with no changes"

    # V4: every mode-rect line names Design or Content, and both are there
    $labels = @(Get-Content $tracePath | ForEach-Object {
        if ($_ -match '\[editor\] mode-rect label="([^"]*)"') { $Matches[1] } } | Sort-Object -Unique)
    $results += Report (($labels -join ",") -eq "Content,Design") ("V4: the top bar shows Design and Content only ({0})" -f ($labels -join ","))

    # V5: nothing selected (Escape clears the selection), then Content
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd
    Click-Mode $ctx "Content"
    $m = Last-Trace '\[editor\] mode=(\w+) zone="([^"]*)"'
    $results += Report ($m[1] -eq "Content" -and $m[2] -eq "alerts") ("V5: first zone with content '{0}'" -f $m[2])

    # V6
    Type-IntoItem $ctx "XY"
    $results += Report ((Count-Trace '\[content\] \S+ sel=\d+ caret=\d+ dirty=1 .*text="[^"]*XY') -gt 0) "V6: typing marks the content changed"

    # V7
    $designsBefore = Count-Trace '\[editor\] mode=Design'
    Click-Mode $ctx "Design"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Report ((Count-Trace '\[editor\] mode=Design') -eq $designsBefore -and (Get-Mode "Content").Chosen -eq 1) "V7: Cancel stays in Content"

    # V8: Design, Tab to Don't save, Enter
    Click-Mode $ctx "Design"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_TAB
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $same = [System.Linq.Enumerable]::SequenceEqual([byte[]]$contentBackup, [byte[]][System.IO.File]::ReadAllBytes($contentPath))
    $results += Report ((Count-Trace '\[editor\] mode=Design') -eq $designsBefore + 1 -and $same) "V8: Don't save leaves content.gzl unchanged"

    # V9: Content, type, Design, Enter (Save)
    Click-Mode $ctx "Content"
    Type-IntoItem $ctx "QZ"
    Click-Mode $ctx "Design"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $saved = [System.IO.File]::ReadAllText($contentPath)
    $results += Report ((Count-Trace '\[editor\] mode=Design') -eq $designsBefore + 2 -and $saved.Contains("QZ")) "V9: Save writes content.gzl"

    # V11: Content again with nothing selected (alerts)
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd
    Click-Mode $ctx "Content"
    $results += Report (($null -ne (Get-PanelPoint "zone:main")) -and ($null -ne (Get-PanelPoint "zone:alerts")) -and
                        ($null -ne (Get-PanelPoint "slide0"))) "V11: zones and slides listed"

    # V12
    Click-Panel $ctx "zone:main"
    $m = Last-Trace '\[editor\] mode=(\w+) zone="([^"]*)"'
    $results += Report ($m[1] -eq "Content" -and $m[2] -eq "main") ("V12: switched to '{0}'" -f $m[2])

    # V13: + Text, then the top bar's Undo and Redo
    $chips = Chip-Count
    Click-Panel $ctx "add0"
    $added = (Chip-Count) -eq $chips + 1
    $undo = Click-Bar $ctx "Undo"
    $undone = $undo -and (Chip-Count) -eq $chips -and (Count-Trace '\[content\] undo ') -gt 0
    $redo = Click-Bar $ctx "Redo"
    $redone = $redo -and (Chip-Count) -eq $chips + 1 -and (Count-Trace '\[content\] redo ') -gt 0
    $results += Report $added "V13a: + Text adds an item"
    $results += Report $undone "V13b: the top bar's Undo removes it"
    $results += Report $redone "V13c: the top bar's Redo brings it back"

    # V14
    Click-Panel $ctx "add-slide"
    $results += Report (($null -ne (Get-PanelPoint "slide1")) -and (Hosted-Field "slide") -eq "0.1") ("V14a: new slide chosen ({0})" -f (Hosted-Field "slide"))
    Click-Panel $ctx "slide0"
    $results += Report ((Hosted-Field "slide") -eq "0.0") ("V14b: slide card chosen ({0})" -f (Hosted-Field "slide"))

    # V15
    Click-Panel $ctx "mode1"
    $results += Report ((Count-Trace '\[content\] mode sel=') -gt 0) "V15a: Still sets the mode"
    $userClip = Save-UserClipboard
    try {
        Set-Clipboard -Value "-"
        Click-Panel $ctx "copy"
        $clip = (Get-Clipboard -Raw)
    } finally { Restore-UserClipboard $userClip }
    $results += Report ($clip -match '^<slide mode="static">') "V15b: Copy gives the slide's markup"

    # V16
    Click-Panel $ctx "pause"
    $p1 = Hosted-Field "paused"
    Click-Panel $ctx "pause"
    $p2 = Hosted-Field "paused"
    $restarts = Count-Trace '\[content\] restart '
    Click-Panel $ctx "restart"
    $results += Report ($p1 -eq "1" -and $p2 -eq "0") ("V16a: Pause {0}, Play {1}" -f $p1, $p2)
    $results += Report ((Count-Trace '\[content\] restart ') -eq $restarts + 1) "V16b: Restart"

    # V17
    $chips = Chip-Count
    Click-Panel $ctx "chip0"
    Click-Panel $ctx "dup"
    $dup = (Chip-Count) -eq $chips + 1
    Click-Panel $ctx "del-item"
    $results += Report ($dup -and (Chip-Count) -eq $chips) "V17: Duplicate then Delete"

    # V18: the first text item gets Pulse
    Click-Panel $ctx "chip0"
    if ($null -eq (Get-PanelPoint "effect1")) {
        $n = Chip-Count
        for ($i = 1; $i -lt $n -and $null -eq (Get-PanelPoint "effect1"); $i++) { Click-Panel $ctx "chip$i" }
    }
    $hasEffect = $null -ne (Get-PanelPoint "effect1")
    if ($hasEffect) { Click-Panel $ctx "effect1" }
    $results += Report ($hasEffect -and (Count-Trace '\[content\] effect sel=') -gt 0) "V18: Pulse"

    # V19: the saved-state pill saves the content
    $saves = Count-Trace '\[content\] saved '
    $clicked = Click-Bar $ctx "Not saved"
    Sync-Editor -Hwnd $ctx.Hwnd
    $saved = [System.IO.File]::ReadAllText($contentPath)
    $results += Report ($clicked -and (Count-Trace '\[content\] saved ') -eq $saves + 1 -and $saved.Contains('mode="static"')) "V19: Not saved pill saves"

    # V21 (V15 made this slide Still)
    $stillSpeed = Hosted-Has "speed"
    Click-Panel $ctx "mode0"
    $results += Report ((-not $stillSpeed) -and (Hosted-Has "speed")) "V21: Speed only for a scrolling slide"

    # V22
    $label = Last-Trace '\[content\] hosted .* label0="([^"]*)"'
    $results += Report (($null -ne $label) -and $label[1].StartsWith("plain gold") -and -not $label[1].Contains("RDY") -and
                        $label[1].Contains("{weather.temp_high}")) ("V22: card words '{0}'" -f $(if ($label) { $label[1] } else { "" }))

    # V23: the first badge (RDY, type ready) gets another type from its menu
    Click-Panel $ctx "chip4"
    $hasType = $null -ne (Get-PanelPoint "badge-type")
    if ($hasType) {
        Click-Panel $ctx "badge-type"
        Press-Key -Hwnd $ctx.Hwnd -Vk 0x28
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
        Sync-Editor -Hwnd $ctx.Hwnd
    }
    $results += Report ($hasType -and (Count-Trace '\[content\] badge-type sel=4') -gt 0) "V23: badge Type changed"

    # V24
    $results += Report ((Count-Trace '\[editor\] status-path "Main > Slide 1 > Badge"') -gt 0) "V24: status line path"
    # V25: a second save in the same session (no warning about another program)
    $saves = Count-Trace '\[content\] saved '
    Click-Bar $ctx "Not saved" | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $saved = [System.IO.File]::ReadAllText($contentPath)
    $results += Report ((Count-Trace '\[content\] saved ') -eq $saves + 1 -and $saved.Contains('<badge type="bulletin"')) "V25: second save"

    # V20
    $designsBefore = Count-Trace '\[editor\] mode=Design'
    Click-Panel $ctx "open-motion"
    $results += Report ((Count-Trace '\[editor\] mode=Design') -eq $designsBefore + 1) "V20a: back in Design"
    $results += Expect-Trace $tracePath '\[inspector\] reveal key=behavior' "V20b"
    Sync-Editor -Hwnd $ctx.Hwnd

    # V10: a double-click on a zone enters Content mode with it
    DblClick-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "alerts"
    $m = Last-Trace '\[editor\] mode=(\w+) zone="([^"]*)"'
    $results += Report ($m[1] -eq "Content" -and $m[2] -eq "alerts") ("V10: double-click enters {0} '{1}'" -f $m[1], $m[2])
}
finally {
    Stop-Editor -Ctx $ctx
    [System.IO.File]::WriteAllBytes($contentPath, $contentBackup)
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
