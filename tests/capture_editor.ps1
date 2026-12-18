# ──────────────────────────────────────────────────────────────────────
# Editor capture (GLAZELINE_CAPTURE_EDITOR=1): the whole editor window offscreen, no window.
#
# A copy of the shipped layouts and content goes into a temp data folder; the app runs with
# the shipped Ticker, the headlines zone selected, the default size and start, scale 2.
# Checks:
#   E1 each of two runs exits 0 and writes frame_00000.png and capture.txt;
#   E2 the PNG is 8-bit RGBA and exactly twice the default window size (1600 x 900);
#   E3 capture.txt starts at the default editor start (1 s);
#   E4 the picture is the editor, not the strip alone: every pixel is opaque (the strip
#      capture leaves the area outside the strip clear) and it has many distinct colors;
#   E5 the two runs write byte-identical PNGs (deterministic);
#   E6 GLAZELINE_CAPTURE_SIZE sets the size (1280x720 gives 2560 x 1440);
#   E7 a zone id that isn't in the layout exits 2 (setup) and writes no frame.
#   E8 a height below the editor's minimum exits 2, writes no frame, and capture.txt names
#      the minimum;
#   E9 GLAZELINE_CAPTURE_POINTER just inside the right edge of headlines draws its side
#      handle: the picture differs from E1's, and only near the pointer;
#   E10 a pointer outside the window exits 2.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

$scenarioName = "capture_editor"
$SCALE        = 2
$DEFAULT_W    = 1600          # kCaptureEditorW / kCaptureEditorH in main.cpp
$DEFAULT_H    = 900
$START_SEC    = 1.0           # kCaptureEditorStartSec
$MIN_COLORS   = 1000          # the editor's text, glass and strip give many more
$POINTER_X    = 1137          # just inside the right edge of headlines at the default size
$POINTER_Y    = 487           # (the strip's middle), in window layout units
$NEAR         = 40            # E9: changed pixels lie this close to the pointer (layout units)
$LOW_H        = 400           # below the Ticker editor's minimum height

$repo = Resolve-Path (Join-Path $PSScriptRoot "..")
$exe  = Join-Path $repo "build\glazeline.exe"
if (-not (Test-Path $exe)) { Write-Output "FAIL: glazeline.exe not found (run build.bat first)"; exit 2 }

$script:fails  = New-Object System.Collections.Generic.List[string]
$script:checks = 0
function Check([bool]$ok, [string]$name, [string]$text = "") {
    ++$script:checks
    if (-not $ok) { $script:fails.Add("$name $text".Trim()); Write-Host "  FAIL  $name $text" }
}

# ── A copy of the shipped data ──
$tmp  = Join-Path ([IO.Path]::GetTempPath()) ("glazeline_capture_editor_" + $PID)
$data = Join-Path $tmp "data"
New-Item -ItemType Directory -Force (Join-Path $data "profiles") | Out-Null
$assets = Join-Path $repo "assets"
Copy-Item (Join-Path $assets "config.json"), (Join-Path $assets "content.gzl"), (Join-Path $assets "values.gzl") $data
Copy-Item (Join-Path $assets "profiles\*.json") (Join-Path $data "profiles")

$CLEAR = @("GLAZELINE_EDITOR_MODE", "GLAZELINE_DEBUG_OVERLAY", "GLAZELINE_DEVELOPER_VIEW", "GLAZELINE_INSPECTOR_TRACE",
           "GLAZELINE_TRACE_LOG", "GLAZELINE_PERF", "GLAZELINE_COLORS_PATH", "GLAZELINE_CHROME_CACHE",
           "GLAZELINE_CAPTURE_FRAMES", "GLAZELINE_CAPTURE_START", "GLAZELINE_CAPTURE_FPS", "GLAZELINE_CAPTURE_SIZE",
           "GLAZELINE_CAPTURE_POINTER")
function Run-Capture([string]$outDir, [hashtable]$extra = @{}) {
    $vars = @{
        GLAZELINE_DATA_DIR        = $data
        GLAZELINE_CAPTURE_DIR     = $outDir
        GLAZELINE_CAPTURE_SCALE   = $SCALE
        GLAZELINE_CAPTURE_PROFILE = "Ticker"
        GLAZELINE_CAPTURE_EDITOR  = "1"
        GLAZELINE_CAPTURE_SELECT  = "headlines"
    }
    foreach ($k in $extra.Keys) { $vars[$k] = $extra[$k] }
    $keep = @{}
    foreach ($v in $CLEAR + @($vars.Keys)) {
        $keep[$v] = [Environment]::GetEnvironmentVariable($v); [Environment]::SetEnvironmentVariable($v, $null)
    }
    try {
        foreach ($k in $vars.Keys) { [Environment]::SetEnvironmentVariable($k, [string]$vars[$k]) }
        & $exe | Out-Null
        return $LASTEXITCODE
    } finally {
        foreach ($v in $keep.Keys) { [Environment]::SetEnvironmentVariable($v, $keep[$v]) }
    }
}

# PNG header: width, height, bit depth, color type (6 = RGBA).
function Read-PngHeader([string]$path) {
    $b = [IO.File]::ReadAllBytes($path)
    $be = { param($o) ([int]$b[$o] -shl 24) -bor ([int]$b[$o + 1] -shl 16) -bor ([int]$b[$o + 2] -shl 8) -bor [int]$b[$o + 3] }
    return @{ W = (& $be 16); H = (& $be 20); Depth = [int]$b[24]; Color = [int]$b[25] }
}

Add-Type -TypeDefinition @"
using System;
using System.Collections.Generic;
public static class CaptureEditorPixels {
    // The lowest alpha and the number of distinct colors in 32bpp ARGB rows.
    public static int[] Stats(byte[] px, int stride, int w, int h) {
        int minA = 255;
        var seen = new HashSet<int>();
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                int o = y * stride + x * 4;
                if (px[o + 3] < minA) minA = px[o + 3];
                seen.Add(px[o] | (px[o + 1] << 8) | (px[o + 2] << 16));
            }
        return new int[] { minA, seen.Count };
    }
    // Count of differing pixels and their bounding box: { n, x0, y0, x1, y1 }.
    public static int[] DiffBox(byte[] a, byte[] b, int stride, int w, int h) {
        int n = 0, x0 = w, y0 = h, x1 = -1, y1 = -1;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                int o = y * stride + x * 4;
                if (a[o] == b[o] && a[o + 1] == b[o + 1] && a[o + 2] == b[o + 2]) continue;
                ++n;
                if (x < x0) x0 = x; if (y < y0) y0 = y; if (x > x1) x1 = x; if (y > y1) y1 = y;
            }
        return new int[] { n, x0, y0, x1, y1 };
    }
}
"@
function Read-Pixels([string]$path) {
    $bmp = New-Object System.Drawing.Bitmap $path
    try {
        $fmt = [System.Drawing.Imaging.PixelFormat]::Format32bppArgb
        $bd  = $bmp.LockBits([System.Drawing.Rectangle]::new(0, 0, $bmp.Width, $bmp.Height),
                             [System.Drawing.Imaging.ImageLockMode]::ReadOnly, $fmt)
        $px  = New-Object byte[] ($bd.Stride * $bmp.Height)
        [System.Runtime.InteropServices.Marshal]::Copy($bd.Scan0, $px, 0, $px.Length)
        $bmp.UnlockBits($bd)
        return @{ Px = $px; Stride = $bd.Stride; W = $bmp.Width; H = $bmp.Height }
    } finally { $bmp.Dispose() }
}
function Read-Stats([string]$path) {
    $bmp = New-Object System.Drawing.Bitmap $path
    try {
        $fmt = [System.Drawing.Imaging.PixelFormat]::Format32bppArgb
        $bd  = $bmp.LockBits([System.Drawing.Rectangle]::new(0, 0, $bmp.Width, $bmp.Height),
                             [System.Drawing.Imaging.ImageLockMode]::ReadOnly, $fmt)
        $px  = New-Object byte[] ($bd.Stride * $bmp.Height)
        [System.Runtime.InteropServices.Marshal]::Copy($bd.Scan0, $px, 0, $px.Length)
        $bmp.UnlockBits($bd)
        $s = [CaptureEditorPixels]::Stats($px, $bd.Stride, $bmp.Width, $bmp.Height)
        return @{ MinAlpha = $s[0]; Colors = $s[1] }
    } finally { $bmp.Dispose() }
}

try {
    $pngs = @()
    foreach ($i in 1, 2) {
        $out  = Join-Path $tmp "run$i"
        $code = Run-Capture $out
        $png  = Join-Path $out "frame_00000.png"
        Check ($code -eq 0 -and (Test-Path $png) -and (Test-Path (Join-Path $out "capture.txt"))) "E1 run $i" "exit $code"
        $pngs += $png
    }
    if ($script:fails.Count -gt 0) { throw "capture did not run" }

    # E2 size and format.
    $hd = Read-PngHeader $pngs[0]
    $wantW = $DEFAULT_W * $SCALE; $wantH = $DEFAULT_H * $SCALE
    Check ($hd.W -eq $wantW -and $hd.H -eq $wantH) "E2 size" "$($hd.W)x$($hd.H) (want ${wantW}x${wantH})"
    Check ($hd.Depth -eq 8 -and $hd.Color -eq 6) "E2 format" "depth $($hd.Depth) color type $($hd.Color) (want 8, 6)"

    # E3 start time.
    $line = @(Get-Content (Join-Path $tmp "run1\capture.txt") | Where-Object { $_ -like "frame=*" })[0]
    $t = if ($line -match ' t=([\d.]+)') { [double]$Matches[1] } else { -1 }
    Check ([math]::Abs($t - $START_SEC) -lt 1e-6) "E3 start" "t = $t (want $START_SEC)"

    # E4 the whole window, opaque, with the editor's detail.
    $st = Read-Stats $pngs[0]
    Check ($st.MinAlpha -eq 255) "E4 opaque" "lowest alpha $($st.MinAlpha)"
    Check ($st.Colors -ge $MIN_COLORS) "E4 detail" "$($st.Colors) colors (want at least $MIN_COLORS)"

    # E5 deterministic.
    Check ((Get-FileHash $pngs[0]).Hash -eq (Get-FileHash $pngs[1]).Hash) "E5 byte-identical across runs"

    # E6 a set size.
    $out  = Join-Path $tmp "size"
    $code = Run-Capture $out @{ GLAZELINE_CAPTURE_SIZE = "1280x720" }
    $png  = Join-Path $out "frame_00000.png"
    if ($code -eq 0 -and (Test-Path $png)) {
        $hd = Read-PngHeader $png
        Check ($hd.W -eq 2560 -and $hd.H -eq 1440) "E6 size 1280x720" "$($hd.W)x$($hd.H)"
    } else { Check $false "E6 size 1280x720" "exit $code" }

    # E7 an unknown zone.
    $out  = Join-Path $tmp "nozone"
    $code = Run-Capture $out @{ GLAZELINE_CAPTURE_SELECT = "no_such_zone" }
    Check ($code -eq 2 -and -not (Test-Path (Join-Path $out "frame_00000.png"))) "E7 unknown zone" "exit $code"

    # E8 a height below the editor's minimum.
    $out  = Join-Path $tmp "low"
    $code = Run-Capture $out @{ GLAZELINE_CAPTURE_SIZE = "1600x$LOW_H" }
    $log  = Join-Path $out "capture.txt"
    $said = (Test-Path $log) -and ((Get-Content $log -Raw) -match "height $LOW_H is below the editor's minimum \d+")
    Check ($code -eq 2 -and $said -and -not (Test-Path (Join-Path $out "frame_00000.png"))) "E8 height below the minimum" "exit $code, log names the minimum: $said"

    # E9 the pretend pointer shows the side handle, near the pointer only.
    $out  = Join-Path $tmp "pointer"
    $code = Run-Capture $out @{ GLAZELINE_CAPTURE_POINTER = "$POINTER_X,$POINTER_Y" }
    $png  = Join-Path $out "frame_00000.png"
    if ($code -eq 0 -and (Test-Path $png)) {
        $a = Read-Pixels $pngs[0]; $b = Read-Pixels $png
        $d = [CaptureEditorPixels]::DiffBox($a.Px, $b.Px, $a.Stride, $a.W, $a.H)
        $px = $POINTER_X * $SCALE; $py = $POINTER_Y * $SCALE; $near = $NEAR * $SCALE
        $inside = $d[0] -gt 0 -and $d[1] -ge $px - $near -and $d[3] -le $px + $near -and
                  $d[2] -ge $py - $near -and $d[4] -le $py + $near
        Check $inside "E9 side handle near the pointer" ("{0} pixels changed in x {1}-{2}, y {3}-{4} (pointer at {5},{6})" -f $d[0], $d[1], $d[3], $d[2], $d[4], $px, $py)
    } else { Check $false "E9 side handle near the pointer" "exit $code" }

    # E10 a pointer outside the window.
    $out  = Join-Path $tmp "pointer_out"
    $code = Run-Capture $out @{ GLAZELINE_CAPTURE_POINTER = "$($DEFAULT_W + 10),10" }
    Check ($code -eq 2) "E10 pointer outside the window" "exit $code"
} catch {
    if ($script:fails.Count -eq 0) { $script:fails.Add("INFRA $_") }
} finally {
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
}

if ($script:fails.Count -eq 0) { Write-Output "PASS: $scenarioName -- $($script:checks) checks"; exit 0 }
Write-Output "FAIL: $scenarioName -- $($script:fails.Count) of $($script:checks) checks failed: $($script:fails -join '; ')"
exit 1
