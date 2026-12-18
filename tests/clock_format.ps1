# ──────────────────────────────────────────────────────────────────────
# clock_chrome.hours (12 | 24) and clock_chrome.seconds set the clock's format.
#
# Works on a temporary copy of tests/fixtures/data (in tests/_runs) with four layouts added
# (1280 x 48, clock 140, one Fill zone); the fixtures themselves are not touched. Reads the
# clock-text trace line ("[glazeline] clock-text text=...", emitted when the text changes).
#   "Clock 12"       no keys: "h:MM AM/PM", no leading zero (the look it always had).
#   "Clock 12 Secs"  seconds true: "h:MM:SS AM/PM".
#   "Clock 24"       hours 24: "HH:MM".
#   "Clock 24 Secs"  hours 24, seconds true: "HH:MM:SS".
#   V1 — The newest clock text has the layout's format.
#   V2 — Its hour and minute are the computer's (checked against the time before and after
#        the read, so a minute turning over in between still passes).
#   V3 — With seconds on, the clock text changes at least MIN_SECOND_CHANGES times over
#        WATCH_SEC seconds (it redraws every second while the editor is otherwise idle).
# Never clicks, never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "clock_format"
$results = @()

$WATCH_SEC          = 4
$MIN_SECOND_CHANGES = 3
$FIRST_TEXT_TRIES   = 80
$FIRST_TEXT_STEP_MS = 50    # poll interval
# The editor keeps drawing for 2 s after any message (kEditorSettleSec in main.cpp).
$SETTLE_MS          = 2500

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse

function Write-Layout([string]$file, [string]$name, [string]$clockKeys) {
    $json = @"
{
  "name": "$name",
  "container_width": 1280,
  "container_height": 48,
  "brand": { "width": 168 },
  "clock": { "width": 140 },
  "zones": [ { "role": "cf_zone", "id": "cf_zone", "layout_mode": "static" } ],
  "profile_layout": { "type": "row", "children": [ { "zone": "cf_zone", "flex": 1 } ] },
  "clock_chrome": { "fade_width": 96$clockKeys }
}
"@
    Set-Content (Join-Path $tmp "profiles\$file") $json -NoNewline
}
Write-Layout "clock-12.json"      "Clock 12"      ""
Write-Layout "clock-12-secs.json" "Clock 12 Secs" ", `"seconds`": true"
Write-Layout "clock-24.json"      "Clock 24"      ", `"hours`": 24"
Write-Layout "clock-24-secs.json" "Clock 24 Secs" ", `"hours`": 24, `"seconds`": true"

# Pattern, and how to read hour / minute from the match.
$cases = @(
    @{ Name = "Clock 12";      Pat = '^([1-9]|1[0-2]):([0-5]\d) (AM|PM)$';          H24 = $false; Secs = $false }
    @{ Name = "Clock 12 Secs"; Pat = '^([1-9]|1[0-2]):([0-5]\d):[0-5]\d (AM|PM)$';  H24 = $false; Secs = $true }
    @{ Name = "Clock 24";      Pat = '^([01]\d|2[0-3]):([0-5]\d)$';                 H24 = $true;  Secs = $false }
    @{ Name = "Clock 24 Secs"; Pat = '^([01]\d|2[0-3]):([0-5]\d):[0-5]\d$';         H24 = $true;  Secs = $true }
)

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-ClockTexts([string]$tracePath) {
    if (-not (Test-Path $tracePath)) { return @() }
    return @(Select-String -Path $tracePath -Pattern 'clock-text text="([^"]*)"' |
             ForEach-Object { $_.Matches[0].Groups[1].Value })
}
# "h:mm" or "HH:mm" for a time, in the layout's hours.
function Format-HourMinute([datetime]$t, [bool]$h24) {
    if ($h24) { return $t.ToString("HH:mm") }
    return $t.ToString("h:mm")
}

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp
try {
    foreach ($c in $cases) {
        $name = $c.Name
        $slug = ($name -replace '[^A-Za-z0-9]+', '_').Trim('_')
        $tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.$slug.log"
        Write-Host "-- $name"
        Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$name`"}" -NoNewline
        $ctx = Boot-Editor -ProfileName $name -TracePath $tracePath -WindowW 1920 -WindowH 600 -NoOverlay
        try {
            $texts = @()
            for ($t = 0; $t -lt $FIRST_TEXT_TRIES -and $texts.Count -eq 0; ++$t) {
                Start-Sleep -Milliseconds $FIRST_TEXT_STEP_MS
                $texts = @(Get-ClockTexts $tracePath)
            }
            $before = Get-Date
            $texts = @(Get-ClockTexts $tracePath)
            $after = Get-Date
            $last = $(if ($texts.Count) { $texts[-1] } else { "" })

            # V1
            $m = [regex]::Match($last, $c.Pat)
            $results += Report $m.Success ("{0} V1: clock text '{1}' matches {2}" -f $name, $last, $c.Pat)
            # V2
            if ($m.Success) {
                $hm = $(if ($c.Secs) { $last.Substring(0, $last.LastIndexOf(':')) } else { ($last -split ' ')[0] })
                $hm = ($hm -split ' ')[0]
                $want = @((Format-HourMinute $before $c.H24), (Format-HourMinute $after $c.H24),
                          (Format-HourMinute $before.AddMinutes(-1) $c.H24))
                $results += Report ($want -contains $hm) ("{0} V2: hour:minute {1} (now {2})" -f $name, $hm, $want[1])
            }
            # V3
            if ($c.Secs) {
                # Let the editor's after-input frames (kEditorSettleSec) run out first, so
                # only its idle tick draws.
                Start-Sleep -Milliseconds $SETTLE_MS   # time: the after-input frames run out
                $n0 = @(Get-ClockTexts $tracePath).Count
                Start-Sleep -Seconds $WATCH_SEC   # time: clock ticks being counted
                $n1 = @(Get-ClockTexts $tracePath).Count
                $results += Report ($n1 - $n0 -ge $MIN_SECOND_CHANGES) `
                    ("{0} V3: {1} clock text changes in {2} s (want >= {3})" -f $name, ($n1 - $n0), $WATCH_SEC, $MIN_SECOND_CHANGES)
            }
        }
        finally { Stop-Editor -Ctx $ctx }
    }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
