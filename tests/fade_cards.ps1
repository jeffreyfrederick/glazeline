# ──────────────────────────────────────────────────────────────────────
# fade_cards.ps1 -- the same three effect cards, OVERLAY, SHADOW and FADE, on a zone, the
# brand and the clock: each with its switch, in that order; edits write their keys, Undo
# puts them back and "Not saved" goes away when the layout matches its file again; the
# EDGES card says "Taper".
#
# Works on a temporary copy of tests/fixtures/data (tests/_runs/fade_cards_data). Layout:
# "Ticker Brand Clock Fixture": zone headlines (overlay on, no shadow, no fade; extends past
# both sides), brand (shadow carried from brand_chrome.shadow_width, no fade), clock (overlay
# on; fade carried from clock_chrome.fade_width 96, no shadow). The fixture is format 1: on
# load the carried shadow and fade become effects.regions keys.
#
# Zone headlines:
#   Z1  the three cards, in order, with switches     Z2  fade off: summary and caption
#   Z3  Fade on: "Not saved"; Undo: off and "Saved"; Redo
#   Z4  Edge Both     Z5  Width 120     Z6  Shadow on     Z7  Overlay off     Z8  Fade off
#       each: one commit, the card's summary changes, Undo / Redo
#   Z9  Save: regions.headlines.fade {false, both, 120}, .shadow on, .overlay enabled false
#   Z10 EDGES: "Taper", and "Taper width" once a taper is on (Undo)
# Brand:
#   B1  the three cards, in order, with switches     B2  Fade on, Undo, "Saved", Redo
#   B3  the edge line says right, and left after Side -> Right end (Undo)
#   B4  Fade width 80     B5  Overlay on     B6  Shadow off
#   B7  Save: regions.brand.fade {true, 80} with no side, .overlay on, .shadow enabled false
# Clock:
#   C1  the three cards, in order, with switches; the fade shows the carried-over 96 (a key)
#   C2  Fade width 120; Undo gives 96 and "Saved"; Redo
#   C3  Fade off      C4  Overlay off     C5  Shadow on
#   C6  Save: regions.clock.fade {false, 120} with no side, .overlay enabled false, .shadow on;
#       format 2, so no clock_chrome block
#
# FADE_CARDS_SHOTS=<folder>: also saves window pictures of the cards on each.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "fade_cards"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$VK_RETURN = 0x0D; $VK_BACK = 0x08; $VK_END = 0x23
$WM_COMMAND = 0x0111; $CMD_SAVE = 9; $CMD_UNDO = 12; $CMD_REDO = 13
$profileName = "Ticker Brand Clock Fixture"
$shots = $env:FADE_CARDS_SHOTS
$QUIET_WAIT_MS = 6000  # the editor went quiet: 2 s after the last message, plus a tick

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
$layoutPath = Join-Path $tmp "profiles\ticker-brand-clock.json"
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Count-Trace([string]$pattern) {
    return @(Get-Content $tracePath | Where-Object { $_ -match $pattern }).Count
}
function Last-Match([string]$pattern) {
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pattern) { $m = $Matches.Clone() } }
    return $m
}
function Card([string]$key) {
    $m = Last-Match ('card-text key=' + [regex]::Escape($key) + ' summary="([^"]*)" caption="([^"]*)"')
    if ($null -eq $m) { return $null }
    return [pscustomobject]@{ Summary = $m[1]; Caption = $m[2] }
}
function Summary([string]$key) { $c = Card $key; if ($null -eq $c) { return "" }; return $c.Summary }
function Edge-Line([string]$key) {
    $m = Last-Match ('card-edge key=' + [regex]::Escape($key) + ' text="([^"]*)"')
    if ($null -eq $m) { return "" }
    return $m[1]
}
function Widget-State([string]$which) {
    $m = Last-Match "\[inspector\] widget-state which=$which (.*)$"
    if ($null -eq $m) { return "" }
    return $m[1]
}
function Saved-State {
    $m = Last-Match '\[editor\] bar-rect label="(Saved|Not saved[^"]*)" live='
    if ($null -eq $m) { return "" }
    return $m[1]
}
function Chrome-Rect([string]$which) {
    $m = Last-Match "chrome-rect which=$which stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
    if ($null -eq $m) { return $null }
    return @{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
}
# Scrolls the panel until the rect the getter returns is on screen, then returns it.
function Visible([scriptblock]$get) {
    for ($i = 0; $i -lt 10; ++$i) {
        $r = & $get
        if ($null -eq $r) { Sync-Editor -Hwnd $ctx.Hwnd; continue }
        if ($r.Y -lt 60) {
            Scroll-Wheel -Hwnd $ctx.Hwnd -X ($r.X + 4) -Y 300 -Notches 2
        } elseif ($r.Y + $r.H -gt $ctx.MainH - 80) {
            Scroll-Wheel -Hwnd $ctx.Hwnd -X ($r.X + 4) -Y 300 -Notches -2
        } else { return $r }
    }
    return (& $get)
}
function Click-Rect($r) { Click-Field -Hwnd $ctx.Hwnd -Rect $r; Sync-Editor -Hwnd $ctx.Hwnd }
function Type-Into($rect, [string]$text) {
    Click-Field -Hwnd $ctx.Hwnd -Rect $rect
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_END
    for ($i = 0; $i -lt 8; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
    Type-Text -Hwnd $ctx.Hwnd -Text $text
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Post-Command([int]$cmd) {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Switch-Rect([string]$field, [string]$zone) {
    return Visible { Get-FieldRect -TracePath $tracePath -FieldId $field -Zone $zone }
}
# The three cards: each header and switch is there, and the headers come in order.
function Check-Cards([string]$tag, [string]$zone, [string[]]$keys) {
    $ys = @()
    foreach ($k in $keys) {
        $h = Get-HeaderRect -TracePath $tracePath -Key $k
        $script:results += Report ($null -ne $h) "${tag}: card $k is shown"
        if ($null -ne $h) { $ys += $h.Y }
    }
    $script:results += Report (($ys.Count -eq 3) -and ($ys[0] -lt $ys[1]) -and ($ys[1] -lt $ys[2])) "${tag}: Overlay, Shadow, Fade in that order (y $($ys -join ', '))"
    foreach ($f in @("OverlayEnabled", "ShadowEnabled", "FadeEnabled")) {
        $script:results += Report ($null -ne (Get-FieldRect -TracePath $tracePath -FieldId $f -Zone $zone)) "${tag}: $f switch"
    }
}
# One edit: one mutating commit; the check holds after it, the before-check after Undo, and
# the after-check again after Redo.
function Check-Edit([string]$tag, [string]$field, [scriptblock]$act, [scriptblock]$after,
                    [scriptblock]$before, [string]$what) {
    $commits = Count-Trace "commit field=$field .*committed=1 mutated=1"
    & $act
    $script:results += Report ((Count-Trace "commit field=$field .*committed=1 mutated=1") -eq $commits + 1) "${tag}a: $field commits once"
    $script:results += Report (& $after) "${tag}b: $what"
    Post-Command $CMD_UNDO
    $script:results += Report (& $before) "${tag}c: Undo puts it back"
    Post-Command $CMD_REDO
    $script:results += Report (& $after) "${tag}d: Redo brings it again"
}
# Switch on, "Not saved", Undo, "Saved", Redo (the layout starts saved).
function Check-NotSaved([string]$tag, [scriptblock]$act, [scriptblock]$after, [scriptblock]$before) {
    $results0 = (Saved-State) -eq "Saved"
    & $act
    $script:results += Report ($results0 -and (& $after) -and ((Saved-State) -like "Not saved*")) "${tag}a: on, and 'Not saved' ($(Saved-State))"
    Post-Command $CMD_UNDO
    $script:results += Report ((& $before) -and ((Saved-State) -eq "Saved")) "${tag}b: Undo: off, and 'Saved' again ($(Saved-State))"
    Post-Command $CMD_REDO
    $script:results += Report (& $after) "${tag}c: Redo: on"
}
function Save-And-Read {
    Post-Command $CMD_SAVE
    return (Get-Content $layoutPath -Raw -Encoding UTF8 | ConvertFrom-Json)
}
function Has-Prop($o, [string]$name) { return ($null -ne $o) -and ($o.PSObject.Properties.Name -contains $name) }
function Shot([string]$name, [string]$firstKey) {
    if (-not $shots) { return }
    $h = Get-HeaderRect -TracePath $tracePath -Key $firstKey
    for ($i = 0; $i -lt 12 -and $null -ne $h -and ($h.Y -gt 200 -or $h.Y -lt 80); ++$i) {
        Scroll-Wheel -Hwnd $ctx.Hwnd -X ($h.X + 4) -Y 300 -Notches $(if ($h.Y -lt 80) { 1 } else { -1 })
        $h = Get-HeaderRect -TracePath $tracePath -Key $firstKey
    }
    # Every fade any input started (hover, glow, scrollbars) is over before the picture. The
    # mark comes after the sync, so every input is handled.
    Sync-Editor -Hwnd $ctx.Hwnd
    $m = Get-TraceMark $tracePath
    $null = Wait-Trace -TracePath $tracePath -Pattern '^\[editor\] input animation done$' -Since $m -TimeoutMs $QUIET_WAIT_MS
    Capture-Window -Hwnd $ctx.Hwnd -OutPath (Join-Path $shots "$name.png")
}

Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
$ctx = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 1300 -AutoFit -NoOverlay
try {

    # ═══ Zone: headlines ═══
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "headlines" | Out-Null
    $results += Expect-Trace $tracePath '\[inspector\] title name="headlines" kind="Zone"' "Z0"
    Check-Cards "Z1" "headlines" @("effects.overlay", "effects.shadow", "effects.fade")
    $c = Card "effects.fade"
    $results += Report (($null -ne $c) -and $c.Summary -eq "Off" -and
                        $c.Caption -eq "This zone's text thins out to nothing toward an edge. Its background stays.") "Z2: fade off ('$($c.Summary)' / '$($c.Caption)')"
    $c = Card "effects.overlay"
    $results += Report (($null -ne $c) -and $c.Caption -eq "A gradient over this zone's own content.") "Z2b: overlay caption '$($c.Caption)'"

    Check-NotSaved "Z3" {
        Click-Rect (Switch-Rect "FadeEnabled" "headlines")
    } { (Summary "effects.fade") -eq "Right edge · 96 px" } { (Summary "effects.fade") -eq "Off" }

    Check-Edit "Z4" "FadeSide" {
        Click-Rect (Visible { Get-SegmentRect -TracePath $tracePath -FieldId "FadeSide" -Choice "Both" -Zone "headlines" })
    } { (Summary "effects.fade") -eq "Both edges · 96 px" } { (Summary "effects.fade") -eq "Right edge · 96 px" } "Edge Both"
    $c = Card "effects.fade"
    $results += Report ($c.Caption -eq "This zone's text thins out to nothing toward both edges. Its background stays.") "Z4e: caption '$($c.Caption)'"
    $l = Get-SegmentRect -TracePath $tracePath -FieldId "FadeSide" -Choice "Left" -Zone "headlines"
    $r = Get-SegmentRect -TracePath $tracePath -FieldId "FadeSide" -Choice "Right" -Zone "headlines"
    $b = Get-SegmentRect -TracePath $tracePath -FieldId "FadeSide" -Choice "Both" -Zone "headlines"
    $results += Report (($null -ne $l) -and ($null -ne $r) -and ($null -ne $b) -and $b.Chosen -eq 1 -and $l.Chosen -eq 0) "Z4f: Left / Right / Both, Both chosen"

    Check-Edit "Z5" "FadeCardWidth" {
        Type-Into (Visible { Get-SliderValueRect -TracePath $tracePath -FieldId "FadeCardWidth" -Zone "headlines" }) "120"
    } { (Summary "effects.fade") -eq "Both edges · 120 px" } { (Summary "effects.fade") -eq "Both edges · 96 px" } "Width 120"

    Check-Edit "Z6" "ShadowEnabled" {
        Click-Rect (Switch-Rect "ShadowEnabled" "headlines")
    } { (Summary "effects.shadow") -eq "Right edge · 12 px · 95%" } { (Summary "effects.shadow") -eq "Off" } "Shadow on"
    $c = Card "effects.shadow"
    $results += Report ($c.Caption -eq "A dark fade cast from this zone's right edge onto what is beside it.") "Z6e: caption '$($c.Caption)'"

    Check-Edit "Z7" "OverlayEnabled" {
        Click-Rect (Switch-Rect "OverlayEnabled" "headlines")
    } { (Summary "effects.overlay") -eq "Off" } { (Summary "effects.overlay") -ne "Off" -and (Summary "effects.overlay") -ne "" } "Overlay off"

    # The picture: overlay back on for it, then off again (two more undo steps).
    if ($shots) {
        Click-Rect (Switch-Rect "OverlayEnabled" "headlines")
        Shot "zone_cards" "effects.overlay"
        Post-Command $CMD_UNDO
    }

    Check-Edit "Z8" "FadeEnabled" {
        Click-Rect (Switch-Rect "FadeEnabled" "headlines")
    } { (Summary "effects.fade") -eq "Off" } { (Summary "effects.fade") -eq "Both edges · 120 px" } "Fade off"

    $j = Save-And-Read
    $f = $j.effects.regions.headlines.fade
    $results += Report (($null -ne $f) -and $f.enabled -eq $false -and $f.side -eq "both" -and $f.width -eq 120) "Z9a: regions.headlines.fade off, both, 120"
    $s = $j.effects.regions.headlines.shadow
    $results += Report (($null -ne $s) -and $s.enabled -eq $true -and $s.side -eq "right" -and $s.width -eq 12) "Z9b: regions.headlines.shadow on, right, 12"
    $o = $j.effects.regions.headlines.overlay
    $results += Report (($null -ne $o) -and $o.enabled -eq $false -and $null -ne $o.gradient) "Z9c: regions.headlines.overlay off, gradient kept"
    $results += Report ((Saved-State) -eq "Saved") "Z9d: 'Saved' after Save"

    # Z10: EDGES says Taper.
    Click-Rect (Visible { Get-HeaderRect -TracePath $tracePath -Key "render" })
    $results += Expect-Trace $tracePath 'row-label card=render label="Taper"' "Z10a"
    $results += Refute-Trace $tracePath 'row-label card=render label="Fade' "Z10b"
    $before = Count-Trace 'row-label card=render label="Taper width"'
    Click-Rect (Visible { Get-FieldRect -TracePath $tracePath -FieldId "FadeEdgesLeft" -Zone "headlines" })
    $results += Report ($null -ne (Get-FieldRect -TracePath $tracePath -FieldId "FadeWidth" -Zone "headlines")) "Z10c: Taper Left on shows its width field"
    $results += Report ((Count-Trace 'row-label card=render label="Taper width"') -gt $before) "Z10d: 'Taper width' shows once a taper is on"
    Post-Command $CMD_UNDO
    $results += Report ((Saved-State) -eq "Saved") "Z10e: Undo: 'Saved'"

    # ═══ Brand ═══
    $cr = Chrome-Rect "brand"
    Click-At -Hwnd $ctx.Hwnd -X ($cr.X + [int]($cr.W / 2)) -Y ($cr.Y + [int]($cr.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath '\[inspector\] title name="Brand"' "B0"
    Check-Cards "B1" "brand" @("chrome.brand.overlay", "chrome.brand.shadow", "chrome.brand.fade")
    $results += Report ((Widget-State "brand") -match 'fade=0 fade_w=96 fade_key=0') "B1e: fade off, 96 ($(Widget-State 'brand'))"
    $c = Card "chrome.brand.fade"
    $results += Report ($c.Caption -eq "The content beside the brand thins out to nothing before it reaches the brand.") "B1f: fade caption '$($c.Caption)'"
    $c = Card "chrome.brand.shadow"
    $results += Report ($c.Caption -eq "A dark fade cast from the brand's right edge onto what is beside it.") "B1g: shadow caption '$($c.Caption)'"
    $results += Report ((Edge-Line "chrome.brand.shadow") -eq "Edge: right, toward the content (follows Side).") "B1h: shadow edge line '$(Edge-Line 'chrome.brand.shadow')'"

    Check-NotSaved "B2" {
        Click-Rect (Switch-Rect "FadeEnabled" "brand")
    } { (Widget-State "brand") -match 'fade=1 fade_w=96 fade_key=1' } { (Widget-State "brand") -match 'fade=0 fade_w=96 fade_key=0' }
    $results += Report ((Edge-Line "chrome.brand.fade") -eq "Edge: right, toward the content (follows Side).") "B3a: fade edge line '$(Edge-Line 'chrome.brand.fade')'"
    Check-Edit "B3" "WidgetSide" {
        Click-Rect (Visible { Get-SegmentRect -TracePath $tracePath -FieldId "WidgetSide" -Choice "Right end" -Zone "brand" })
    } { (Edge-Line "chrome.brand.fade") -eq "Edge: left, toward the content (follows Side)." } {
        (Edge-Line "chrome.brand.fade") -eq "Edge: right, toward the content (follows Side)." } "edge line follows Side"
    Post-Command $CMD_UNDO   # Side back to the left end
    $results += Report ((Edge-Line "chrome.brand.fade") -eq "Edge: right, toward the content (follows Side).") "B3e: Side back, edge line right"

    Check-Edit "B4" "FadeCardWidth" {
        Type-Into (Visible { Get-SliderValueRect -TracePath $tracePath -FieldId "FadeCardWidth" -Zone "brand" }) "80"
    } { (Widget-State "brand") -match 'fade=1 fade_w=80 ' } { (Widget-State "brand") -match 'fade=1 fade_w=96 ' } "Width 80"
    Check-Edit "B5" "OverlayEnabled" {
        Click-Rect (Switch-Rect "OverlayEnabled" "brand")
    } { (Summary "chrome.brand.overlay") -ne "Off" -and (Summary "chrome.brand.overlay") -ne "" } { (Summary "chrome.brand.overlay") -eq "Off" } "Overlay on"
    Shot "brand_cards" "chrome.brand.overlay"
    Check-Edit "B6" "ShadowEnabled" {
        Click-Rect (Switch-Rect "ShadowEnabled" "brand")
    } { (Widget-State "brand") -match 'shadow=0 shadow_w=12' } { (Widget-State "brand") -match 'shadow=1 shadow_w=12' } "Shadow off"

    $j = Save-And-Read
    $f = $j.effects.regions.brand.fade
    $results += Report (($null -ne $f) -and $f.enabled -eq $true -and $f.width -eq 80 -and -not (Has-Prop $f "side")) "B7a: regions.brand.fade on, 80, no side"
    $o = $j.effects.regions.brand.overlay
    $results += Report (($null -ne $o) -and $o.enabled -eq $true) "B7b: regions.brand.overlay on"
    $s = $j.effects.regions.brand.shadow
    $results += Report (($null -ne $s) -and $s.enabled -eq $false -and $s.width -eq 12) "B7c: regions.brand.shadow off, width kept"

    # ═══ Clock ═══
    $cr = Chrome-Rect "clock"
    Click-At -Hwnd $ctx.Hwnd -X ($cr.X + [int]($cr.W / 2)) -Y ($cr.Y + [int]($cr.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath '\[inspector\] title name="Clock"' "C0"
    Check-Cards "C1" "clock" @("chrome.clock.overlay", "chrome.clock.shadow", "chrome.clock.fade")
    $results += Report ((Widget-State "clock") -match 'fade=1 fade_w=96 fade_key=1') "C1e: fade carried over, 96 ($(Widget-State 'clock'))"
    $results += Report ((Summary "chrome.clock.fade") -eq "Left edge · 96 px") "C1f: fade summary '$(Summary 'chrome.clock.fade')'"
    $results += Report ((Edge-Line "chrome.clock.fade") -eq "Edge: left, toward the content (follows Side).") "C1g: edge line '$(Edge-Line 'chrome.clock.fade')'"
    $c = Card "chrome.clock.fade"
    $results += Report ($c.Caption -eq "The content beside the clock thins out to nothing before it reaches the clock.") "C1h: fade caption '$($c.Caption)'"
    $c = Card "chrome.clock.overlay"
    $results += Report ($c.Caption -eq "A gradient over the clock's own content.") "C1i: overlay caption '$($c.Caption)'"

    $results += Report ((Saved-State) -eq "Saved") "C2a: starts 'Saved'"
    Check-Edit "C2" "FadeCardWidth" {
        Type-Into (Visible { Get-SliderValueRect -TracePath $tracePath -FieldId "FadeCardWidth" -Zone "clock" }) "120"
    } { (Widget-State "clock") -match 'fade=1 fade_w=120 fade_key=1' } {
        ((Widget-State "clock") -match 'fade=1 fade_w=96 fade_key=1') -and ((Saved-State) -eq "Saved") } "Width 120"
    Shot "clock_cards" "chrome.clock.overlay"
    Check-Edit "C3" "FadeEnabled" {
        Click-Rect (Switch-Rect "FadeEnabled" "clock")
    } { (Widget-State "clock") -match 'fade=0 fade_w=120 fade_key=1' } { (Widget-State "clock") -match 'fade=1 fade_w=120 fade_key=1' } "Fade off"
    Check-Edit "C4" "OverlayEnabled" {
        Click-Rect (Switch-Rect "OverlayEnabled" "clock")
    } { (Summary "chrome.clock.overlay") -eq "Off" } { (Summary "chrome.clock.overlay") -ne "Off" } "Overlay off"
    Check-Edit "C5" "ShadowEnabled" {
        Click-Rect (Switch-Rect "ShadowEnabled" "clock")
    } { (Widget-State "clock") -match 'shadow=1 .*shadow_key=1' } { (Widget-State "clock") -match 'shadow=0 .*shadow_key=0' } "Shadow on"

    $j = Save-And-Read
    $f = $j.effects.regions.clock.fade
    $results += Report (($null -ne $f) -and $f.enabled -eq $false -and $f.width -eq 120 -and -not (Has-Prop $f "side")) "C6a: regions.clock.fade off, 120, no side"
    $o = $j.effects.regions.clock.overlay
    $results += Report (($null -ne $o) -and $o.enabled -eq $false -and $null -ne $o.gradient) "C6b: regions.clock.overlay off, gradient kept"
    $s = $j.effects.regions.clock.shadow
    $results += Report (($null -ne $s) -and $s.enabled -eq $true) "C6c: regions.clock.shadow on"
    $results += Report (($j.format -eq 2) -and -not (Has-Prop $j "clock_chrome")) "C6d: saved in format 2, no clock_chrome"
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
