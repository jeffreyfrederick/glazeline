# ──────────────────────────────────────────────────────────────────────
# Strip capture (GLAZELINE_CAPTURE_DIR): 3 frames of the shipped Ticker, no window.
#
# A copy of the shipped layouts and content goes into a temp data folder; the app runs twice
# with GLAZELINE_CAPTURE_START=4 (past the scroll's 3.5 s start delay), 3 frames, 60 fps,
# scale 2. Checks:
#   C1 each run exits 0 and writes frame_00000..00002.png and capture.txt;
#   C2 every PNG is 8-bit RGBA (32-bit with alpha) and exactly twice the strip's size;
#   C3 capture.txt: the frames are 1/60 s apart, and the headlines scroll moves by exactly
#      one 1/60 s step (the default speed / 60) from frame 1 to frame 2;
#   C4 pixels: frame 2 is frame 1 moved left by that step (2 x 100 / 60 = 3.33 px at scale
#      2): the best whole-pixel shift is 3 and the fitted shift is within 0.5 px of 3.33;
#   C5 the two runs write byte-identical PNGs (deterministic).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

$scenarioName  = "capture_strip"
$FPS           = 60
$SCALE         = 2
$START_SEC     = 4            # past the default scroll delay (3.5 s, app_config.h ScrollAnim)
$FRAMES        = 3
$SCROLL_SPEED  = 100.0        # default scroll speed, layout units per second (ScrollAnim)
$STEP_EPS      = 0.001        # float rounding in the scroll sum
$SHIFT_TOL_PX  = 0.5          # fitted pixel shift vs the expected one
$MAX_SHIFT_PX  = 8            # shifts tried in C4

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
$tmp  = Join-Path ([IO.Path]::GetTempPath()) ("glazeline_capture_strip_" + $PID)
$data = Join-Path $tmp "data"
New-Item -ItemType Directory -Force (Join-Path $data "profiles") | Out-Null
$assets = Join-Path $repo "assets"
Copy-Item (Join-Path $assets "config.json"), (Join-Path $assets "content.gzl"), (Join-Path $assets "values.gzl") $data
Copy-Item (Join-Path $assets "profiles\*.json") (Join-Path $data "profiles")
$ticker = Get-Content (Join-Path $assets "profiles\ticker.json") -Raw | ConvertFrom-Json
$wantW = [int]$ticker.strip.width  * $SCALE
$wantH = [int]$ticker.strip.height * $SCALE

$CLEAR = @("GLAZELINE_EDITOR_MODE", "GLAZELINE_DEBUG_OVERLAY", "GLAZELINE_DEVELOPER_VIEW", "GLAZELINE_INSPECTOR_TRACE",
           "GLAZELINE_TRACE_LOG", "GLAZELINE_PERF", "GLAZELINE_COLORS_PATH")
function Run-Capture([string]$outDir) {
    $vars = @{
        GLAZELINE_DATA_DIR        = $data
        GLAZELINE_CAPTURE_DIR     = $outDir
        GLAZELINE_CAPTURE_FRAMES  = $FRAMES
        GLAZELINE_CAPTURE_START   = $START_SEC
        GLAZELINE_CAPTURE_FPS     = $FPS
        GLAZELINE_CAPTURE_SCALE   = $SCALE
        GLAZELINE_CAPTURE_PROFILE = "Ticker"
    }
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

# Gray levels of a PNG: @{ W; H; L = int[] }.
function Read-Luma([string]$path) {
    $bmp = New-Object System.Drawing.Bitmap $path
    try {
        $fmt = [System.Drawing.Imaging.PixelFormat]::Format32bppArgb
        $bd  = $bmp.LockBits([System.Drawing.Rectangle]::new(0, 0, $bmp.Width, $bmp.Height),
                             [System.Drawing.Imaging.ImageLockMode]::ReadOnly, $fmt)
        $px  = New-Object byte[] ($bd.Stride * $bmp.Height)
        [System.Runtime.InteropServices.Marshal]::Copy($bd.Scan0, $px, 0, $px.Length)
        $bmp.UnlockBits($bd)
        return @{ W = $bmp.Width; H = $bmp.Height; L = [CaptureShift]::Luma($px, $bd.Stride, $bmp.Width, $bmp.Height) }
    } finally { $bmp.Dispose() }
}

Add-Type -TypeDefinition @"
using System;
public static class CaptureShift {
    public static int[] Luma(byte[] px, int stride, int w, int h) {
        var l = new int[w * h];
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                int o = y * stride + x * 4;
                l[y * w + x] = (px[o] * 114 + px[o + 1] * 587 + px[o + 2] * 299) / 1000;
            }
        return l;
    }
    // Mean squared difference between b(x) and a(x + s) over columns [x0, x1), for s = 0..maxS.
    public static double[] Scores(int[] la, int[] lb, int w, int h, int x0, int x1, int maxS) {
        var r = new double[maxS + 1];
        for (int s = 0; s <= maxS; ++s) {
            double sum = 0; long n = 0;
            for (int y = 0; y < h; ++y)
                for (int x = x0; x < x1 && x + s < w; ++x) {
                    double d = lb[y * w + x] - la[y * w + x + s];
                    sum += d * d; ++n;
                }
            r[s] = sum / Math.Max(1, n);
        }
        return r;
    }
}
"@

try {
    $runs = @()
    foreach ($i in 1, 2) {
        $out  = Join-Path $tmp "run$i"
        $code = Run-Capture $out
        $pngs = @(0..($FRAMES - 1) | ForEach-Object { Join-Path $out ("frame_{0:D5}.png" -f $_) })
        $have = @($pngs | Where-Object { Test-Path $_ }).Count
        Check ($code -eq 0 -and $have -eq $FRAMES -and (Test-Path (Join-Path $out "capture.txt"))) "C1 run $i" "exit $code, $have of $FRAMES frames"
        $runs += , @{ Out = $out; Pngs = $pngs }
    }
    if ($script:fails.Count -gt 0) { throw "capture did not run" }

    # C2 size and format.
    foreach ($p in $runs[0].Pngs) {
        $hd = Read-PngHeader $p
        Check ($hd.W -eq $wantW -and $hd.H -eq $wantH) "C2 size $(Split-Path -Leaf $p)" "$($hd.W)x$($hd.H) (want ${wantW}x${wantH})"
        Check ($hd.Depth -eq 8 -and $hd.Color -eq 6) "C2 format $(Split-Path -Leaf $p)" "depth $($hd.Depth) color type $($hd.Color) (want 8, 6)"
    }

    # C3 the stepped clock and the scroll step.
    $lines = @(Get-Content (Join-Path $runs[0].Out "capture.txt") | Where-Object { $_ -like "frame=*" })
    $t = @(); $scroll = @()
    foreach ($l in $lines) {
        if ($l -match ' t=([\d.]+)')                 { $t += [double]$Matches[1] }
        if ($l -match 'headlines:[^ ]*scroll=([\d.]+)') { $scroll += [double]$Matches[1] }
    }
    Check ($t.Count -eq $FRAMES -and $scroll.Count -eq $FRAMES) "C3 capture.txt lines" "$($t.Count) times, $($scroll.Count) scroll values"
    if ($t.Count -eq $FRAMES -and $scroll.Count -eq $FRAMES) {
        Check ([math]::Abs($t[0] - $START_SEC) -lt 1e-6) "C3 start" "t0 = $($t[0])"
        foreach ($k in 1..($FRAMES - 1)) {
            Check ([math]::Abs(($t[$k] - $t[$k - 1]) - 1.0 / $FPS) -lt 1e-6) "C3 frame $k time step" "$($t[$k] - $t[$k - 1])"
        }
        $step = $scroll[2] - $scroll[1]
        Check ([math]::Abs($step - $SCROLL_SPEED / $FPS) -lt $STEP_EPS) "C3 scroll step frame 1 -> 2" ("{0:F4} (want {1:F4})" -f $step, ($SCROLL_SPEED / $FPS))
    }

    # C4 frame 2 is frame 1 moved left by one step. Columns between the brand and the clock's
    # fade, where only the headlines move.
    $hashes = $runs[0].Pngs | ForEach-Object { (Get-FileHash $_).Hash }
    Check ($hashes[1] -ne $hashes[2]) "C4 frame 2 differs from frame 1"
    $x0 = (168 + 12) * $SCALE                      # brand width (ticker.json) and a margin
    $x1 = (1280 - 140 - 96 - 12) * $SCALE          # clock width and its fade (ticker.json), a margin
    $a = Read-Luma $runs[0].Pngs[1]; $b = Read-Luma $runs[0].Pngs[2]
    $sc = [CaptureShift]::Scores($a.L, $b.L, $a.W, $a.H, $x0, $x1, $MAX_SHIFT_PX)
    $best = 0
    for ($s = 1; $s -le $MAX_SHIFT_PX; ++$s) { if ($sc[$s] -lt $sc[$best]) { $best = $s } }
    $fit = [double]$best
    if ($best -gt 0 -and $best -lt $MAX_SHIFT_PX) {
        $den = $sc[$best - 1] - 2 * $sc[$best] + $sc[$best + 1]
        if ($den -gt 0) { $fit = $best + 0.5 * ($sc[$best - 1] - $sc[$best + 1]) / $den }
    }
    $wantShift = $SCALE * $SCROLL_SPEED / $FPS
    Check ($best -eq [math]::Round($wantShift)) "C4 whole-pixel shift" "$best (want $([math]::Round($wantShift)))"
    Check ([math]::Abs($fit - $wantShift) -lt $SHIFT_TOL_PX) "C4 fitted shift" ("{0:F2} px (want {1:F2})" -f $fit, $wantShift)
    Write-Host ("  shift frame 1 -> 2: best {0} px, fitted {1:F2} px (want {2:F2})" -f $best, $fit, $wantShift)

    # C5 deterministic.
    foreach ($k in 0..($FRAMES - 1)) {
        $h1 = (Get-FileHash $runs[0].Pngs[$k]).Hash; $h2 = (Get-FileHash $runs[1].Pngs[$k]).Hash
        Check ($h1 -eq $h2) "C5 frame $k byte-identical across runs"
    }
} catch {
    if ($script:fails.Count -eq 0) { $script:fails.Add("INFRA $_") }
} finally {
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
}

if ($script:fails.Count -eq 0) { Write-Output "PASS: $scenarioName -- $($script:checks) checks"; exit 0 }
Write-Output "FAIL: $scenarioName -- $($script:fails.Count) of $($script:checks) checks failed: $($script:fails -join '; ')"
exit 1
