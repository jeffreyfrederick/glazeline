# ──────────────────────────────────────────────────────────────────────
# The brand and clock are items of the compiled strip, so a frame drawn before the strip
# compiles would have neither. None is: the very first frames after startup, after a layout
# switch, after a switch to a layout that fails, and after a switch back, all draw both.
#
# Starts the strip itself (not the editor) on a temporary copy of tests/fixtures/data with
# "Strip Failed" added: 1280 x 48, brand 168, clock 120, and a layout that names a zone it
# does not have (it fails, so only the brand and clock are placed). The renderer's
# frame-widgets trace names what each of the first frames draws (the window has no readback,
# so this is the per-frame check); the strip is also captured from the screen, as fast as
# possible, and the brand's and clock's text must show in every capture. Both layouts are
# the same size, so a switch does not resize the window.
#   V1 — Startup (Ticker Brand Clock Fixture, 1280 x 48): frames 1-5 are compiled, at the
#        artboard width, with the brand at 0,0 168x48 and the clock at 1140,0 140x48.
#   V2 — Startup: brand and clock text in every capture (from the end of the window's
#        fade-in, which the screen shows dimmed).
#   V3 — Switch to Strip Failed: frames 1-5 compiled, brand 0,0 168x48, clock 1160,0 120x48
#        (full height: a failed layout places no zone row for them to attach to).
#   V4 — Strip Failed: brand and clock text in every capture from the switch on.
#   V5 — Switch back to Ticker Brand Clock Fixture: frames 1-5 compiled, as in V1.
#   V6 — No frame in the whole run was drawn before its strip compiled (compiled=0).
#
# Reads the frame-widgets trace and captured pixels; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "strip_widgets_first_frames"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$WM_COMMAND       = 0x0111
$CMD_PROFILE_BASE = 100   # editor_chrome.h: layout i is command 100 + i
$PROBE_FRAMES     = 5     # main.cpp TraceFrameWidgets: kWidgetProbeFrames
$GRABS            = 12    # captures after each event
$GRAB_STEP_MS     = 25
$TEXT_LEVEL       = 110   # a channel above this is text (the zone backgrounds are darker)
$TEXT_MIN_PX      = 15    # bright pixels that say the text is there
$FADE_IN_MS       = 600   # Windows fades a new window in; captures before that read dim

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
Set-Content (Join-Path $tmp "profiles\strip-failed.json") @'
{
  "name": "Strip Failed",
  "container_width": 1280,
  "container_height": 48,
  "brand": { "width": 168 },
  "clock": { "width": 120 },
  "zones": [ { "role": "headlines", "id": "headlines" } ],
  "profile_layout": { "type": "row", "children": [ { "zone": "missing_zone", "flex": 1 } ] }
}
'@ -NoNewline

# Layout index = place in the sorted file list (config_parse: ordinal sort, _template.json skipped).
$files = [string[]]@(Get-ChildItem (Join-Path $tmp "profiles") -Filter "*.json" | ForEach-Object { $_.Name } |
                     Where-Object { $_ -ne "_template.json" })
[Array]::Sort($files, [StringComparer]::Ordinal)
$idxFailed = [Array]::IndexOf($files, "strip-failed.json")
$idxTicker = [Array]::IndexOf($files, "ticker-brand-clock.json")
if ($idxFailed -lt 0 -or $idxTicker -lt 0) { Write-Output "INFRA: layout files not found"; exit 2 }

# The frame-widgets lines for a layout, in order.
function Get-Probe([string]$layout) {
    $out = @()
    if (-not (Test-Path $tracePath)) { return $out }
    $pat = 'frame-widgets n=(\d+) layout="' + [regex]::Escape($layout) +
           '" compiled=(\d) compiled_w=(-?\d+) artboard_w=(-?\d+) brand=(-?\d+),(-?\d+),(-?\d+),(-?\d+) clock=(-?\d+),(-?\d+),(-?\d+),(-?\d+)'
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $pat) {
            $out += @{ N = [int]$Matches[1]; Compiled = [int]$Matches[2]; CW = [int]$Matches[3]; AW = [int]$Matches[4]
                       Brand = @{ X = [int]$Matches[5]; Y = [int]$Matches[6];  W = [int]$Matches[7];  H = [int]$Matches[8] }
                       Clock = @{ X = [int]$Matches[9]; Y = [int]$Matches[10]; W = [int]$Matches[11]; H = [int]$Matches[12] } }
        }
    }
    return $out
}
# Waits for frames 1..PROBE_FRAMES of the latest visit to a layout and checks each one.
function RectText($r) { return ("{0},{1} {2}x{3}" -f $r.X, $r.Y, $r.W, $r.H) }
function Same($a, $b) { return $a.X -eq $b.X -and $a.Y -eq $b.Y -and $a.W -eq $b.W -and $a.H -eq $b.H }
function Check-Frames([string]$layout, [int]$width, $brand, $clock, [int]$visit) {
    $frames = @()
    for ($t = 0; $t -lt 200; ++$t) {
        $all = @(Get-Probe $layout)
        # Visits are runs that start at n=1.
        $runs = @(); $cur = $null
        foreach ($f in $all) {
            if ($f.N -eq 1) { $cur = [System.Collections.ArrayList]::new(); $runs += ,$cur }
            if ($null -ne $cur) { [void]$cur.Add($f) }
        }
        if ($runs.Count -ge $visit) { $frames = @($runs[$visit - 1]) }
        if ($frames.Count -ge $PROBE_FRAMES) { break }
        Start-Sleep -Milliseconds 20   # poll interval
    }
    $bad = @()
    for ($i = 0; $i -lt $PROBE_FRAMES; ++$i) {
        if ($i -ge $frames.Count) { $bad += "frame $($i + 1) missing"; continue }
        $f = $frames[$i]
        if ($f.N -ne $i + 1 -or $f.Compiled -ne 1 -or $f.CW -ne $width -or $f.AW -ne $width -or
            -not (Same $f.Brand $brand) -or -not (Same $f.Clock $clock)) {
            $bad += ("n={0} compiled={1} w={2}/{3} brand {4} clock {5}" -f $f.N, $f.Compiled, $f.CW, $f.AW,
                     (RectText $f.Brand), (RectText $f.Clock))
        }
    }
    return @{ Ok = ($bad.Count -eq 0)
              Text = $(if ($bad.Count -eq 0) { "$PROBE_FRAMES frames, brand $(RectText $brand), clock $(RectText $clock), at $width" }
                       else { $bad -join "; " }) }
}
# Captures the brand and clock rects $GRABS times; returns the smallest text count of each.
function Grab-Widgets($hwnd, $brand, $clock) {
    $minB = [int]::MaxValue; $minC = [int]::MaxValue
    for ($g = 0; $g -lt $GRABS; ++$g) {
        $c = Get-BrightPixelCounts -Hwnd $hwnd -Rects @($brand, $clock) -Level $TEXT_LEVEL
        $minB = [Math]::Min($minB, $c[0]); $minC = [Math]::Min($minC, $c[1])
        Start-Sleep -Milliseconds $GRAB_STEP_MS   # capture window
    }
    return @{ Brand = $minB; Clock = $minC }
}

$savedDataDir = $env:GLAZELINE_DATA_DIR
$proc = $null
try {
    $env:GLAZELINE_DATA_DIR = $tmp
    Set-Content (Join-Path $tmp "settings.json") '{"profile":"Ticker Brand Clock Fixture"}' -NoNewline
    if (Test-Path $tracePath) { Remove-Item $tracePath -Force }
    New-Item -ItemType Directory -Path (Split-Path $tracePath) -Force | Out-Null
    Remove-Item env:GLAZELINE_EDITOR_MODE -ErrorAction SilentlyContinue
    $env:GLAZELINE_INSPECTOR_TRACE = "1"
    $env:GLAZELINE_TRACE_LOG       = $tracePath
    $exe  = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
    $proc = Start-Process -FilePath $exe -PassThru
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 200 -and $hwnd -eq [IntPtr]::Zero; ++$i) {
        Start-Sleep -Milliseconds 20   # poll interval
        $hwnd = [SmokeWin]::FindForProcess("GlazelineTicker", [uint32]$proc.Id)
    }
    if ($hwnd -eq [IntPtr]::Zero) { throw "INFRA -- the strip did not appear" }
    Request-Foreground -Hwnd $hwnd

    # The strip's client area is the artboard: canvas pixels are client pixels.
    $tBrand = @{ X = 0;    Y = 0; W = 168; H = 48 }
    $tClock = @{ X = 1140; Y = 0; W = 140; H = 48 }
    $fBrand = @{ X = 0;    Y = 0; W = 168; H = 48 }
    $fClock = @{ X = 1160; Y = 0; W = 120; H = 48 }

    # V1, V2. The screen shows a new window fading in, so the startup captures begin once
    # the fade is over; the first frames themselves are V1's (the trace).
    Start-Sleep -Milliseconds $FADE_IN_MS   # time: the window fade-in (writes no trace line)
    $px = Grab-Widgets $hwnd $tBrand $tClock
    $c = Check-Frames "Ticker Brand Clock Fixture" 1280 $tBrand $tClock 1
    $results += Report $c.Ok ("V1: startup: " + $c.Text)
    $results += Report (($px.Brand -ge $TEXT_MIN_PX) -and ($px.Clock -ge $TEXT_MIN_PX)) `
        ("V2: startup: fewest text pixels in $GRABS captures: brand {0}, clock {1}" -f $px.Brand, $px.Clock)

    # V3, V4
    [SmokeP]::PostMessageW($hwnd, $WM_COMMAND, [IntPtr]($CMD_PROFILE_BASE + $idxFailed), [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 60   # time: captures start right after the switch
    $px = Grab-Widgets $hwnd $fBrand $fClock
    $c = Check-Frames "Strip Failed" 1280 $fBrand $fClock 1
    $results += Report $c.Ok ("V3: failed layout: " + $c.Text)
    $results += Report (($px.Brand -ge $TEXT_MIN_PX) -and ($px.Clock -ge $TEXT_MIN_PX)) `
        ("V4: failed layout: fewest text pixels in $GRABS captures: brand {0}, clock {1}" -f $px.Brand, $px.Clock)

    # V5
    [SmokeP]::PostMessageW($hwnd, $WM_COMMAND, [IntPtr]($CMD_PROFILE_BASE + $idxTicker), [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 60   # time: as above, right after the switch
    $c = Check-Frames "Ticker Brand Clock Fixture" 1280 $tBrand $tClock 2
    $results += Report $c.Ok ("V5: switch back: " + $c.Text)

    # V6
    $results += Refute-Trace -TracePath $tracePath -Pattern 'frame-widgets .* compiled=0' -VName "V6:"
}
finally {
    if ($proc -and -not $proc.HasExited) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue; Wait-Until { $proc.HasExited } -TimeoutMs 2000 -What "the strip to exit" -NoThrow | Out-Null }
    Remove-Item env:GLAZELINE_INSPECTOR_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_TRACE_LOG       -ErrorAction SilentlyContinue
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
