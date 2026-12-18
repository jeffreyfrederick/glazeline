# ──────────────────────────────────────────────────────────────────────
# widget_add_strip.ps1 -- Add (the left panel's Add section) puts the brand or clock on the
# strip with the shipped look, and says so when the strip itself has to change.
#
# Works on a temporary copy of tests/fixtures/data_v2 (format 2 files), so the saved files
# can be compared byte for byte with what was loaded.
# Shipped Dashboard (a stacked strip, no brand or clock):
#   A1  Add Clock: the status line says "The strip now runs across so the clock can sit at
#       its end."; the clock has its fade on (96 px, a key) and no shadow (no key: off)
#   A2  one Undo takes the clock off and the note away; Save then writes the file exactly as
#       it was (the strip stacked again, no clock, no clock effects)
#   A3  a new session: Add Clock and Save: the strip runs across with the stacked group and
#       the clock last; regions.clock has the fade {true, 96} and the overlay exactly as
#       assets/profiles/ticker.json has them, the overlay at 0.3
# Ticker With Alerts Fixture (across, no brand):
#   B1  Add Brand: no status note (the strip didn't change); the brand's shadow is on, 12 px,
#       0.95, as a key; its fade stays off with no key
#   B2  Save: regions.brand.shadow is exactly ticker.json's
#   B3  switching the shadow off and saving keeps it, off, with its 12 px (not the default)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "widget_add_strip"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$WM_COMMAND = 0x0111; $CMD_SAVE = 9; $CMD_UNDO = 12
$NOTE = "The strip now runs across so the clock can sit at its end."
$ADDED_CLOCK_OVERLAY_OPACITY = 0.3   # the clock overlay's strength in the shipped layouts

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data_v2") $tmp -Recurse
$dashPath   = Join-Path $tmp "profiles\shipped-dashboard.json"
$alertsPath = Join-Path $tmp "profiles\ticker-with-alerts.json"
$dashBytes  = [System.IO.File]::ReadAllBytes($dashPath)
$ticker = Get-Content (Join-Path $PSScriptRoot "..\assets\profiles\ticker.json") -Raw | ConvertFrom-Json

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Json($o) { return ($o | ConvertTo-Json -Compress -Depth 8) }
function Post-Command([int]$cmd) {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Last-Line([string]$pattern) {
    $m = @(Get-Content $tracePath -Encoding UTF8 | Where-Object { $_ -match $pattern })
    if ($m.Count -eq 0) { return $null }
    return $m[-1]
}
function Last-Note {
    $l = Last-Line 'status-note text="'
    if ($null -eq $l) { return "" }
    if ($l -match 'status-note text="(.*)"$') { return $Matches[1] }
    return ""
}
function Widget-State([string]$which) {
    $l = Last-Line "\[inspector\] widget-state which=$which "
    if ($null -eq $l) { return "" }
    return $l
}
function On-Strip([string]$which) {
    $l = Last-Line "widget-strip which=$which on_strip=(\d)"
    if ($null -eq $l -or $l -notmatch "on_strip=(\d)") { return -1 }
    return [int]$Matches[1]
}
# The left panel's Add button for a widget, from the newest left-add lines.
function Add-Rect([string]$label) {
    $r = $null
    foreach ($line in Get-Content $tracePath -Encoding UTF8) {
        if ($line -match "left-add label=`"$label`" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)") {
            $r = @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
        }
    }
    return $r
}
function Click-Add([string]$label) {
    $r = $null
    for ($t = 0; $t -lt 60 -and $null -eq $r; ++$t) { $r = Add-Rect $label; if ($null -eq $r) { Start-Sleep -Milliseconds 50 } }   # poll interval
    if ($null -eq $r) { throw "INFRA -- no Add $label button" }
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Boot([string]$profileName) {
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
    $c = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 1000 -AutoFit -NoOverlay
    return $c
}

try {
    # ═══ A1, A2 ═══
    $ctx = Boot "Shipped Dashboard"
    try {
        Click-Add "Clock"
        $results += Report ((On-Strip "clock") -eq 1) "A1a: the clock is on the strip"
        $results += Report ((Last-Note) -eq $NOTE) "A1b: status note '$(Last-Note)'"
        $results += Report ((Widget-State "clock") -match 'shadow=0 shadow_w=14 shadow_a=0\.95 shadow_key=0 fade=1 fade_w=96 fade_key=1') `
            "A1c: fade on as a key, shadow off with no key ($(Widget-State 'clock'))"
        Post-Command $CMD_UNDO
        $results += Report ((On-Strip "clock") -eq 0) "A2a: one Undo takes the clock off"
        $results += Report ((Last-Note) -ne $NOTE) "A2b: the note is gone ('$(Last-Note)')"
        Post-Command $CMD_SAVE
        $same = [System.Linq.Enumerable]::SequenceEqual([byte[]]$dashBytes, [byte[]][System.IO.File]::ReadAllBytes($dashPath))
        $results += Report $same "A2c: saved after Undo, the file is exactly as it was"
    }
    finally { Stop-Editor -Ctx $ctx }

    # ═══ A3 ═══
    $ctx = Boot "Shipped Dashboard"
    try {
        Click-Add "Clock"
        Post-Command $CMD_SAVE
        $j = Get-Content $dashPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $items = @($j.strip.items)
        $results += Report (($j.strip.direction -eq "across") -and ($items.Count -eq 2) -and
                            ($items[0].direction -eq "stacked") -and ($items[0].gap -eq 4) -and
                            ($items[1].widget -eq "clock")) "A3a: across, the stacked group (gap 4), then the clock"
        $c = $j.effects.regions.clock
        $results += Report ((Json $c.fade) -eq (Json $ticker.effects.regions.clock.fade)) "A3b: clock fade $(Json $c.fade)"
        $results += Report ((Json $c.overlay) -eq (Json $ticker.effects.regions.clock.overlay)) "A3c: clock overlay as ticker.json"
        $results += Report ($null -eq $c.shadow) "A3d: no clock shadow"
        $results += Report ($c.overlay.opacity -eq $ADDED_CLOCK_OVERLAY_OPACITY) "A3e: clock overlay opacity $($c.overlay.opacity) (want $ADDED_CLOCK_OVERLAY_OPACITY)"
    }
    finally { Stop-Editor -Ctx $ctx }

    # ═══ B1 - B3 ═══
    $ctx = Boot "Ticker With Alerts Fixture"
    try {
        $noteBefore = Last-Note
        Click-Add "Brand"
        $results += Report ((On-Strip "brand") -eq 1) "B1a: the brand is on the strip"
        $results += Report ((Last-Note) -eq $noteBefore) "B1b: no strip note ('$(Last-Note)')"
        $results += Report ((Widget-State "brand") -match 'shadow=1 shadow_w=12 shadow_a=0\.95 shadow_key=1 fade=0 fade_w=96 fade_key=0') `
            "B1c: shadow on, 12, 0.95, a key; fade off, no key ($(Widget-State 'brand'))"
        Post-Command $CMD_SAVE
        $j = Get-Content $alertsPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $results += Report ((Json $j.effects.regions.brand.shadow) -eq (Json $ticker.effects.regions.brand.shadow)) `
            "B2: brand shadow $(Json $j.effects.regions.brand.shadow)"

        $f = Get-FieldRect -TracePath $tracePath -FieldId "ShadowEnabled" -Zone "brand"
        if ($null -eq $f) { throw "INFRA -- no brand shadow switch" }
        Click-Field -Hwnd $ctx.Hwnd -Rect $f
        Sync-Editor -Hwnd $ctx.Hwnd
        $results += Report ((Widget-State "brand") -match 'shadow=0 shadow_w=12 .*shadow_key=1') "B3a: shadow off ($(Widget-State 'brand'))"
        Post-Command $CMD_SAVE
        $s = (Get-Content $alertsPath -Raw -Encoding UTF8 | ConvertFrom-Json).effects.regions.brand.shadow
        $results += Report (($null -ne $s) -and ($s.enabled -eq $false) -and ($s.width -eq 12)) "B3b: saved off with its 12 px: $(Json $s)"
    }
    finally { Stop-Editor -Ctx $ctx }
}
finally {
    if ($null -ne $savedDataDir) { $env:GLAZELINE_DATA_DIR = $savedDataDir }
    else { Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue }
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
