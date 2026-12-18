# ──────────────────────────────────────────────────────────────────────
# A solid color for "column.background" in colors.json starts the strip and paints it.
#
# A solid spec (e.g. "#0D0F14") used to leave the strip's background brush empty, so startup
# stopped on a "Direct2D initialization failed." box and the strip never showed.
#
# Starts the strip itself (not the editor) twice on a temporary copy of tests/fixtures/data
# with the shipped assets/colors.json beside it (GLAZELINE_COLORS_PATH) and one layout added:
# "Empty Strip", 960 x 64, a column with no children, brand and clock hidden, so the whole
# strip shows the column background. The first run gives the color as a two-stop gradient
# of that one color (the reference, which takes the same path as any gradient); the second
# gives the same color as a solid spec.
#   S1 — reference run: the window shows and draws frames within START_TIMEOUT_MS.
#   S2 — solid run: the window shows and draws frames within START_TIMEOUT_MS.
#   S3 — the solid run's strip pixel matches the reference run's within LEVEL_TOL per
#        channel (anything drawn over the background is the same in both runs).
#   S4 — the solid run's strip pixel is the solid color within LEVEL_TOL per channel.
# Kills only the processes it started, by id. Never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "solid_column_background"
$runDir = Join-Path $PSScriptRoot "_runs\$scenarioName"
New-Item -ItemType Directory -Force $runDir | Out-Null
$results = @()

$STRIP_W          = 960
$STRIP_H          = 64
$SOLID_HEX        = "#0D0F14"
$SOLID_RGB        = @(0x0D, 0x0F, 0x14)
$LEVEL_TOL        = 2       # per channel, 0..255
$START_TIMEOUT_MS = 10000   # window shown and frames counted
$FADE_IN_MS       = 600     # Windows fades a new window in; captures before that read dim
$EXIT_WAIT_MS     = 3000

Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class SolidBgW {
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
}
'@

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
Set-Content (Join-Path $tmp "profiles\empty-strip.json") @"
{
  "name": "Empty Strip",
  "container_width": $STRIP_W,
  "container_height": $STRIP_H,
  "zones": [],
  "profile_layout": { "type": "column", "children": [] },
  "chrome": { "brand": { "visible": false }, "clock": { "visible": false } }
}
"@ -NoNewline
$colorsPath = Join-Path $tmp "colors.json"
$shippedColors = Get-Content (Join-Path $PSScriptRoot "..\assets\colors.json") -Raw
$columnBgPattern = '("column"\s*:\s*\{\s*"background"\s*:\s*)"[^"]*"'
if ($shippedColors -notmatch $columnBgPattern) { Write-Output "INFRA: no column.background in assets\colors.json"; exit 2 }

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

# Starts the strip with column.background = $spec; returns @{ Started; Pixel = @(R,G,B) }.
# Started means the window is visible and the frame counter has written a line.
function Run-Strip([string]$label, [string]$spec) {
    Set-Content $colorsPath ($shippedColors -replace $columnBgPattern, ('$1"' + $spec + '"')) -NoNewline
    Set-Content (Join-Path $tmp "settings.json") '{"profile":"Empty Strip"}' -NoNewline
    $trace = Join-Path $runDir "$label.log"
    if (Test-Path $trace) { Remove-Item $trace -Force }
    $env:GLAZELINE_TRACE_LOG = $trace
    $exe  = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
    $proc = Start-Process -FilePath $exe -PassThru
    try {
        $started = Wait-Until -TimeoutMs $START_TIMEOUT_MS -What "$label strip to show and draw" -NoThrow {
            if ($script:hwnd -eq [IntPtr]::Zero) { $script:hwnd = [SmokeWin]::FindForProcess("GlazelineTicker", [uint32]$proc.Id) }
            $h = $script:hwnd
            ($h -ne [IntPtr]::Zero) -and [SolidBgW]::IsWindowVisible($h) -and (Test-Path $trace) -and
                (Select-String -Path $trace -Pattern 'frames n=\d+' -Quiet)
        }
        $hwnd = $script:hwnd
        if (-not $started) { return @{ Started = $false; Pixel = $null } }
        Request-Foreground -Hwnd $hwnd
        Start-Sleep -Milliseconds $FADE_IN_MS   # time: the window fade-in (writes no trace line)
        $png = Join-Path $runDir "$label.png"
        Capture-Rect -Hwnd $hwnd -Rect @{ X = 0; Y = 0; W = $STRIP_W; H = $STRIP_H } -OutPath $png
        $bmp = [System.Drawing.Bitmap]::new($png)
        try { $c = $bmp.GetPixel([int]($STRIP_W / 2), [int]($STRIP_H / 2)) } finally { $bmp.Dispose() }
        return @{ Started = $true; Pixel = @([int]$c.R, [int]$c.G, [int]$c.B) }
    }
    finally {
        if (-not $proc.HasExited) {
            Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
            Wait-Until { $proc.HasExited } -TimeoutMs $EXIT_WAIT_MS -What "the strip to exit" -NoThrow | Out-Null
        }
        $script:hwnd = [IntPtr]::Zero
    }
}

function Within($a, $b) {
    if ($null -eq $a -or $null -eq $b) { return $false }
    for ($i = 0; $i -lt 3; ++$i) { if ([Math]::Abs($a[$i] - $b[$i]) -gt $LEVEL_TOL) { return $false } }
    return $true
}
function RgbText($p) { if ($null -eq $p) { return "-" } return ("#{0:X2}{1:X2}{2:X2}" -f $p[0], $p[1], $p[2]) }

$savedDataDir = $env:GLAZELINE_DATA_DIR
$script:hwnd = [IntPtr]::Zero
try {
    $env:GLAZELINE_DATA_DIR    = $tmp
    $env:GLAZELINE_COLORS_PATH = $colorsPath
    $env:GLAZELINE_FRAME_STATS = "1"
    $env:GLAZELINE_INSPECTOR_TRACE = "1"
    Remove-Item env:GLAZELINE_EDITOR_MODE -ErrorAction SilentlyContinue

    $ref   = Run-Strip "gradient" ("linear(180,{0} 0%,{0} 100%)" -f $SOLID_HEX)
    $results += Report $ref.Started ("S1: two-stop gradient of $SOLID_HEX starts (pixel {0})" -f (RgbText $ref.Pixel))
    $solid = Run-Strip "solid" $SOLID_HEX
    $results += Report $solid.Started ("S2: solid $SOLID_HEX starts within $START_TIMEOUT_MS ms (pixel {0})" -f (RgbText $solid.Pixel))
    $results += Report (Within $solid.Pixel $ref.Pixel) `
        ("S3: solid strip {0} matches the gradient strip {1}" -f (RgbText $solid.Pixel), (RgbText $ref.Pixel))
    $results += Report (Within $solid.Pixel $SOLID_RGB) `
        ("S4: solid strip {0} is $SOLID_HEX" -f (RgbText $solid.Pixel))
}
finally {
    Remove-Item env:GLAZELINE_COLORS_PATH     -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_FRAME_STATS     -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_INSPECTOR_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_TRACE_LOG       -ErrorAction SilentlyContinue
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
