# ──────────────────────────────────────────────────────────────────────
# widget_panels.ps1 -- the brand and clock panels: every field writes its key, one undo step
# each, and keys the user never touched stay out of the file.
#
# Works on a temporary copy of tests/fixtures/data (tests/_runs/widget_panels_data) with a
# copy of assets/colors.json (GLAZELINE_COLORS_PATH), so no fixture or shipped file is
# touched. Layout: "Ticker Brand Clock Fixture" (brand 168, clock 140, no widget keys).
# The panel's state is read from its "widget-state" trace line (written whenever it changes).
#
# Session 1, brand:
#   B0  selecting the brand shows the Brand panel; Side "Left end" (already chosen) is a no-op
#   B1  Side -> Right end     B2  Gap -> 20     B3  Width -> 180
#   B4  Shadow width -> 20    B5  Strength -> 50%   B6  Shadow off
#       each: one commit, the state changes, Undo puts it back, Redo brings it again
#   B7  Save (format 2): the brand item last in the strip (right end), gap 20, width 180,
#       effects.regions.brand.shadow {enabled false, width 20, alpha 0.5}; the clock item's
#       keys (hours, seconds, gap) and regions.clock.shadow stay absent
# Session 2, clock:
#   C1  12/24 -> 24-hour   C2  Seconds on   C3  Side -> Left end   C4  Gap -> 8
#   C5  Width -> 150       C6  Size -> 22   C7  Weight -> Black
#   C8  Shadow on (the clock casts none until its key is set)   C9  Shadow width -> 30
#   C10 Strength -> 40%    C11 Text color -> #FFD700 (picker)
#       each: one commit, Undo / Redo as above
#   C12 Save: the clock item's keys and values (first in the strip: left end), its color
#       included; colors.json unchanged; the brand's keys from session 1 are still there
#       (and no color); the clock's overlay is kept
#   C13 the TEXT card's font line names the shared font and where to change it
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "widget_panels"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$VK_RETURN = 0x0D; $VK_ESCAPE = 0x1B; $VK_BACK = 0x08; $VK_END = 0x23; $VK_DOWN = 0x28
$WM_COMMAND = 0x0111; $CMD_SAVE = 9; $CMD_UNDO = 12; $CMD_REDO = 13
# The picker writes this once its close animation is over, after anything the close writes.
$PICKER_CLOSED   = '^\[picker\] closed which=color$'
$PICKER_CLOSE_MS = 5000   # wait limit for the close
$profileName = "Ticker Brand Clock Fixture"

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
$layoutPath = Join-Path $tmp "profiles\ticker-brand-clock.json"
$colorsCopy = Join-Path $tmp "colors.json"
Copy-Item (Join-Path $PSScriptRoot "..\assets\colors.json") $colorsCopy -Force
$colorsBefore = [System.IO.File]::ReadAllText($colorsCopy)

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR    = $tmp
$env:GLAZELINE_COLORS_PATH = $colorsCopy

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Last-State([string]$which) {
    $last = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match "\[inspector\] widget-state which=$which (.*)$") { $last = $Matches[1] }
    }
    return $last
}
function State-Has([string]$which, [string]$pattern) {
    $s = Last-State $which
    return ($null -ne $s) -and ($s -match $pattern)
}
# The brand or clock item of a saved (format 2) layout's strip, and its index.
function Widget-Item($j, [string]$which) {
    $items = @($j.strip.items)
    for ($i = 0; $i -lt $items.Count; ++$i) {
        if ($items[$i].widget -eq $which) { return [pscustomobject]@{ Item = $items[$i]; Index = $i; Count = $items.Count } }
    }
    return $null
}
function Count-Trace([string]$pattern) {
    return @(Get-Content $tracePath | Where-Object { $_ -match $pattern }).Count
}
function Chrome-Rect([string]$which) {
    $r = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match "chrome-rect which=$which stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)") {
            $r = @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
        }
    }
    return $r
}
# Scrolls the panel until the rect the getter returns is on screen, then returns it.
function Visible([scriptblock]$get) {
    for ($i = 0; $i -lt 8; ++$i) {
        $r = & $get
        if ($null -eq $r) { Sync-Editor -Hwnd $ctx.Hwnd; continue }
        if ($r.Y -lt 60) {
            Scroll-Wheel -Hwnd $ctx.Hwnd -X ($r.X + 4) -Y 300 -Notches 2
        } elseif ($r.Y + $r.H -gt $ctx.MainH - 120) {
            Scroll-Wheel -Hwnd $ctx.Hwnd -X ($r.X + 4) -Y 300 -Notches -2
        } else { return $r }
    }
    return (& $get)
}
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
# One edit: run it, expect one mutating commit and the new state; Undo restores the state
# from before, Redo the new one.
function Check-Edit([string]$tag, [string]$which, [string]$field, [scriptblock]$act,
                    [string]$after, [string]$before) {
    $commits = Count-Trace "commit field=$field .*committed=1 mutated=1"
    & $act
    Sync-Editor -Hwnd $ctx.Hwnd
    $ok1 = (Count-Trace "commit field=$field .*committed=1 mutated=1") -eq $commits + 1
    $script:results += Report $ok1 "${tag}a: $field commits once"
    $script:results += Report (State-Has $which $after) "${tag}b: state has '$after' ($(Last-State $which))"
    Post-Command $CMD_UNDO
    $script:results += Report (State-Has $which $before) "${tag}c: Undo gives '$before' ($(Last-State $which))"
    Post-Command $CMD_REDO
    $script:results += Report (State-Has $which $after) "${tag}d: Redo gives '$after'"
}
function Boot-Layout {
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
    $c = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 1000 -AutoFit -NoOverlay
    return $c
}
function Select-Widget([string]$which) {
    $r = Chrome-Rect $which
    if ($null -eq $r -or $r.W -le 0) { throw "INFRA -- no $which on the strip" }
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}

try {
    # ═══ Session 1: brand ═══
    $ctx = Boot-Layout
    try {
        Select-Widget "brand"
        $results += Expect-Trace $tracePath '\[inspector\] title name="Brand"' "B0a"
        $results += Report (State-Has "brand" 'side=left side_set=0 gap=12 gap_set=0 width=168 shadow=1 shadow_w=12 shadow_a=0\.95 shadow_key=1') "B0b: starting state (the format 1 shadow carried into a key on load) ($(Last-State 'brand'))"
        $seg = Visible { Get-SegmentRect -TracePath $tracePath -FieldId "WidgetSide" -Choice "Left end" -Zone "brand" }
        Click-Field -Hwnd $ctx.Hwnd -Rect $seg
        Sync-Editor -Hwnd $ctx.Hwnd
        $results += Expect-Trace $tracePath 'commit field=WidgetSide .*branch=widget committed=1 mutated=0 noop=1' "B0c"
        $results += Report (State-Has "brand" 'side_set=0') "B0d: choosing the shown side sets nothing"

        Check-Edit "B1" "brand" "WidgetSide" {
            Click-Field -Hwnd $ctx.Hwnd -Rect (Visible { Get-SegmentRect -TracePath $tracePath -FieldId "WidgetSide" -Choice "Right end" -Zone "brand" })
        } 'side=right side_set=1' 'side=left side_set=0'
        Check-Edit "B2" "brand" "WidgetGap" {
            Type-Into (Visible { Get-FieldRect -TracePath $tracePath -FieldId "WidgetGap" -Zone "brand" }) "20"
        } 'gap=20 gap_set=1' 'gap=12 gap_set=0'
        Check-Edit "B3" "brand" "ChromeWidth" {
            Type-Into (Visible { Get-FieldRect -TracePath $tracePath -FieldId "ChromeWidth" -Zone "brand" }) "180"
        } 'width=180' 'width=168'
        Check-Edit "B4" "brand" "ShadowWidth" {
            Type-Into (Visible { Get-SliderValueRect -TracePath $tracePath -FieldId "ShadowWidth" -Zone "brand" }) "20"
        } 'shadow=1 shadow_w=20 shadow_a=0\.95 shadow_key=1' 'shadow_w=12 shadow_a=0\.95 shadow_key=1'
        Check-Edit "B5" "brand" "ShadowAlpha" {
            Type-Into (Visible { Get-SliderValueRect -TracePath $tracePath -FieldId "ShadowAlpha" -Zone "brand" }) "50"
        } 'shadow_w=20 shadow_a=0\.5 shadow_key=1' 'shadow_w=20 shadow_a=0\.95'
        Check-Edit "B6" "brand" "ShadowEnabled" {
            Click-Field -Hwnd $ctx.Hwnd -Rect (Visible { Get-FieldRect -TracePath $tracePath -FieldId "ShadowEnabled" -Zone "brand" })
        } 'shadow=0 shadow_w=20' 'shadow=1 shadow_w=20'
        $results += Expect-Trace $tracePath 'card-text key=chrome\.brand\.shadow summary="Off" caption="A dark fade cast from the brand''s left edge onto what is beside it\."' "B6e"

        Post-Command $CMD_SAVE
        $j = Get-Content $layoutPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $b = Widget-Item $j "brand"
        $results += Report (($j.format -eq 2) -and ($null -ne $b) -and ($b.Index -eq $b.Count - 1)) "B7a: format 2, the brand item last (right end)"
        $results += Report (($null -ne $b) -and ($b.Item.gap -eq 20)) "B7b: brand gap 20"
        $results += Report (($null -ne $b) -and ($b.Item.width -eq 180)) "B7c: brand width 180"
        $bs = $j.effects.regions.brand.shadow
        $results += Report (($null -ne $bs) -and ($bs.enabled -eq $false) -and ($bs.width -eq 20) -and ([math]::Abs($bs.alpha - 0.5) -lt 0.001)) "B7d: regions.brand.shadow off, 20, 0.5"
        $cc = (Widget-Item $j "clock").Item
        $results += Report (-not ($cc.PSObject.Properties.Name -contains "hours") -and
                            -not ($cc.PSObject.Properties.Name -contains "seconds")) "B7e: the clock item has no hours/seconds"
        $results += Report (-not ($cc.PSObject.Properties.Name -contains "gap")) "B7f: the clock item has no gap"
        $results += Report ($null -eq $j.effects.regions.clock.shadow) "B7g: regions.clock has no shadow"
    }
    finally { Stop-Editor -Ctx $ctx }

    # ═══ Session 2: clock ═══
    $ctx = Boot-Layout
    try {
        Select-Widget "clock"
        $results += Expect-Trace $tracePath '\[inspector\] title name="Clock"' "C0a"
        $results += Report (State-Has "clock" 'side=right side_set=0 gap=0 gap_set=0 width=140 hours=12 hours_set=0 seconds=0 seconds_set=0 size=20 weight=700 color=#FFFFFF shadow=0 shadow_w=14 shadow_a=0\.95 shadow_key=0') "C0b: starting state ($(Last-State 'clock'))"
        $results += Report ($null -eq (Get-FieldRect -TracePath $tracePath -FieldId "FontFamily" -Zone "clock")) "C0c: no font picker on the clock panel"

        Check-Edit "C1" "clock" "ClockHours" {
            Click-Field -Hwnd $ctx.Hwnd -Rect (Visible { Get-SegmentRect -TracePath $tracePath -FieldId "ClockHours" -Choice "24-hour" -Zone "clock" })
        } 'hours=24 hours_set=1' 'hours=12 hours_set=0'
        Check-Edit "C2" "clock" "ClockSeconds" {
            Click-Field -Hwnd $ctx.Hwnd -Rect (Visible { Get-FieldRect -TracePath $tracePath -FieldId "ClockSeconds" -Zone "clock" })
        } 'seconds=1 seconds_set=1' 'seconds=0 seconds_set=0'
        Check-Edit "C3" "clock" "WidgetSide" {
            Click-Field -Hwnd $ctx.Hwnd -Rect (Visible { Get-SegmentRect -TracePath $tracePath -FieldId "WidgetSide" -Choice "Left end" -Zone "clock" })
        } 'side=left side_set=1' 'side=right side_set=0'
        Check-Edit "C4" "clock" "WidgetGap" {
            Type-Into (Visible { Get-FieldRect -TracePath $tracePath -FieldId "WidgetGap" -Zone "clock" }) "8"
        } 'gap=8 gap_set=1' 'gap=0 gap_set=0'
        Check-Edit "C5" "clock" "ChromeWidth" {
            Type-Into (Visible { Get-FieldRect -TracePath $tracePath -FieldId "ChromeWidth" -Zone "clock" }) "150"
        } 'width=150' 'width=140'
        Check-Edit "C6" "clock" "ClockTextSize" {
            Type-Into (Visible { Get-FieldRect -TracePath $tracePath -FieldId "ClockTextSize" -Zone "clock" }) "22"
        } 'size=22 ' 'size=20 '
        Check-Edit "C7" "clock" "ClockTextWeight" {
            Click-Field -Hwnd $ctx.Hwnd -Rect (Visible { Get-FieldRect -TracePath $tracePath -FieldId "ClockTextWeight" -Zone "clock" })
            Sync-Editor -Hwnd $ctx.Hwnd
            for ($i = 0; $i -lt 6; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DOWN }   # the sixth: Black
            Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
        } 'weight=900' 'weight=700'
        Check-Edit "C8" "clock" "ShadowEnabled" {
            Click-Field -Hwnd $ctx.Hwnd -Rect (Visible { Get-FieldRect -TracePath $tracePath -FieldId "ShadowEnabled" -Zone "clock" })
        } 'shadow=1 shadow_w=14 .*shadow_key=1' 'shadow=0 shadow_w=14 .*shadow_key=0'
        Check-Edit "C9" "clock" "ShadowWidth" {
            Type-Into (Visible { Get-SliderValueRect -TracePath $tracePath -FieldId "ShadowWidth" -Zone "clock" }) "30"
        } 'shadow=1 shadow_w=30 .*shadow_key=1' 'shadow=1 shadow_w=14 .*shadow_key=1'
        Check-Edit "C10" "clock" "ShadowAlpha" {
            Type-Into (Visible { Get-SliderValueRect -TracePath $tracePath -FieldId "ShadowAlpha" -Zone "clock" }) "40"
        } 'shadow_w=30 shadow_a=0\.4 ' 'shadow_w=30 shadow_a=(?!0\.4 )'

        # C11: Text color through the picker's hex field (a draft; one undo step).
        $drafts = Count-Trace '\[inspector\] clock-text-color draft value="#FFD700"'
        Click-Field -Hwnd $ctx.Hwnd -Rect (Visible { Get-FieldRect -TracePath $tracePath -FieldId "ClockTextColor" -Zone "clock" })
        Sync-Editor -Hwnd $ctx.Hwnd
        $results += Expect-Trace $tracePath '\[inspector\] clock-text-color open value="#FFFFFF"' "C11a"
        $hex = $null
        foreach ($line in Get-Content $tracePath) {
            if ($line -match '\[picker\] hex-rect x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') {
                $hex = @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
            }
        }
        if ($null -eq $hex) { throw "C11 INFRA -- no picker hex-rect" }
        Click-Field -Hwnd $ctx.Hwnd -Rect $hex
        Sync-Editor -Hwnd $ctx.Hwnd
        for ($i = 0; $i -lt 10; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
        Type-Text -Hwnd $ctx.Hwnd -Text "#FFD700"
        $mark = Get-TraceMark $tracePath
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
        # Enter chooses the color and closes the picker; the closed line comes after any write.
        $null = Wait-Trace -TracePath $tracePath -Pattern $PICKER_CLOSED -Since $mark -TimeoutMs $PICKER_CLOSE_MS
        $results += Report ((Count-Trace '\[inspector\] clock-text-color draft value="#FFD700"') -eq $drafts + 1) "C11b: one color draft"
        $results += Report (State-Has "clock" 'color=#FFD700') "C11c: state has the new color"
        $results += Report ([System.IO.File]::ReadAllText($colorsCopy) -ceq $colorsBefore) "C11d: colors.json not written before Save"
        Post-Command $CMD_UNDO
        $results += Report (State-Has "clock" 'color=#FFFFFF') "C11e: Undo puts the color back"
        Post-Command $CMD_REDO
        $results += Report (State-Has "clock" 'color=#FFD700') "C11f: Redo brings it again"

        # C13: the font line.
        $results += Expect-Trace $tracePath 'card-text key=chrome\.clock\.text summary="" caption="Font: Geist, shared with the brand and badges\. To change it, edit "family" under "typography" in the layout file\."' "C13"

        Post-Command $CMD_SAVE
        $j = Get-Content $layoutPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $c = Widget-Item $j "clock"
        $cc = $c.Item
        $results += Report (($c.Index -eq 0) -and ($cc.hours -eq 24) -and ($cc.seconds -eq $true)) "C12a: the clock item first (left end), hours 24, seconds true"
        $results += Report (($cc.gap -eq 8) -and ($cc.width -eq 150)) "C12b: clock gap 8, width 150"
        $role = $j.typography.roles.clock
        $results += Report (($role.size -eq 22) -and ($role.weight -eq "black")) "C12c: typography.roles.clock size 22, black"
        $cs = $j.effects.regions.clock.shadow
        $results += Report (($null -ne $cs) -and ($cs.enabled -eq $true) -and ($cs.width -eq 30) -and ([math]::Abs($cs.alpha - 0.4) -lt 0.001)) "C12d: regions.clock.shadow on, 30, 0.4"
        $results += Report ($null -ne $j.effects.regions.clock.overlay) "C12e: the clock's overlay is kept"
        $b = Widget-Item $j "brand"
        $results += Report (($b.Index -eq $b.Count - 1) -and ($b.Item.gap -eq 20)) "C12f: the brand's keys are still there"
        $results += Report ([System.IO.File]::ReadAllText($colorsCopy) -ceq $colorsBefore) "C12g: colors.json unchanged"
        $results += Report ($cc.color -eq "#FFD700") "C12h: the clock item's color #FFD700"
        $results += Report (-not ($b.Item.PSObject.Properties.Name -contains "color")) "C12i: the brand item has no color"
    }
    finally { Stop-Editor -Ctx $ctx }
}
finally {
    Remove-Item env:GLAZELINE_COLORS_PATH -ErrorAction SilentlyContinue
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
