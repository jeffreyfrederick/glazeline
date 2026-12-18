# ──────────────────────────────────────────────────────────────────────
# The editor's kept picture gives the same pixels as drawing the whole window.
#
# While nothing outside the strip changes, the editor redraws only the strip region over its
# last full picture (main.cpp, "Retained editor chrome"). GLAZELINE_CHROME_CACHE=0 turns
# that off. This boots the shipped Ticker layout twice, cache on and cache off, at
# 1920x1000 with the real placement (-AutoFit -NoOverlay), takes the same states in both and
# compares the window pixel for pixel:
#   design     Design, nothing selected
#   zone       Design, the headlines zone selected (glow, frame line, tag, quick bar)
#   brand      Design, the brand selected (a widget's glow and tag)
#   content    Content mode on headlines (the strip in its card, the neighbor dim)
#
# The headlines text scrolls, so its pixels differ from grab to grab. Each process grabs
# every state GRABS times, GRAB_GAP_MS apart; the box around every pixel that changed
# between grabs (in either process), grown by MASK_GROW px, is left out. The clock shows the
# minute, which can change between the two processes, so its rect (traced in Design; in
# Content mode moved by as much as the moving box moved), grown by CLOCK_GROW px, is left out
# too. Everything else must match exactly.
#
#   V0  per state: the cache-on process drew only the strip region while it was grabbed
#       (GLAZELINE_FRAME_STATS: full=0 on the last line before and after), the cache-off one
#       drew the whole window every frame
#   V1  per state: the moving box is smaller than MAX_MASK_FRACTION of the window (the
#       comparison still covers the rest)
#   V2  per state: every pixel outside the moving box and the clock matches
#
# Runs on a temporary copy of assets (never assets itself). PNGs and traces go to
# tests\_runs\chrome_cache_pixels\. Never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "chrome_cache_pixels"
$runDir  = Join-Path $PSScriptRoot "_runs\$scenarioName"
New-Item -ItemType Directory -Force $runDir | Out-Null
$results = @()

$WindowW = 1920; $WindowH = 1000
$GRABS        = 3
$GRAB_GAP_MS  = 150
$MASK_GROW    = 2
# The moving box's text edges vary a little from state to state; the moved clock rect allows
# for that.
$CLOCK_GROW   = 4
# A state where more than this share of the window moves would compare too little.
$MAX_MASK_FRACTION = 0.1
# After a state change the editor keeps drawing the whole window for 2 s after any message
# (kEditorSettleSec), and Content mode's panels open with a tween, then frames redraw only the
# strip region. Cache on: wait for a frame-stats line that drew no full frame (at most
# SETTLE_MS). Cache off draws the whole window every frame, so it waits for the editor
# (Sync-Editor) and then for "[editor] input animation done": the same quiet a strip frame
# needs (no message for 2 s, no fade still moving), written whether the cache is on or off.
$SETTLE_MS    = 8000
$WM_MOUSELEAVE = 0x02A3

Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class CachePx {
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }

    // The box (x0, y0, x1, y1; exclusive) around every pixel that differs between the first
    // image and any other, or null when none does. Every image is w px wide.
    public static int[] ChangedBox(int[][] imgs, int w) {
        var first = imgs[0];
        int x0 = int.MaxValue, y0 = int.MaxValue, x1 = -1, y1 = -1;
        for (int i = 1; i < imgs.Length; ++i) {
            var p = imgs[i];
            if (p.Length != first.Length) return new int[] { 0, 0, w, first.Length / w };
            for (int k = 0; k < p.Length; ++k) {
                if (p[k] == first[k]) continue;
                int x = k % w, y = k / w;
                if (x < x0) x0 = x;
                if (y < y0) y0 = y;
                if (x + 1 > x1) x1 = x + 1;
                if (y + 1 > y1) y1 = y + 1;
            }
        }
        return x1 < 0 ? null : new int[] { x0, y0, x1, y1 };
    }
    // Pixels that differ outside the boxes (four ints each); the first one in "first".
    public static int Compare(int[] pa, int[] pb, int w, int[] boxes, out string first) {
        first = "";
        if (pa.Length != pb.Length) { first = "sizes differ"; return -1; }
        int n = 0;
        for (int k = 0; k < pa.Length; ++k) {
            int x = k % w, y = k / w;
            bool masked = false;
            for (int b = 0; b + 3 < boxes.Length && !masked; b += 4)
                masked = x >= boxes[b] && x < boxes[b + 2] && y >= boxes[b + 1] && y < boxes[b + 3];
            if (masked) continue;
            if (pa[k] != pb[k]) {
                if (n == 0) first = String.Format("x={0} y={1} on={2:X8} off={3:X8}", x, y, pa[k], pb[k]);
                ++n;
            }
        }
        return n;
    }
}
'@ -ErrorAction SilentlyContinue

# A PNG's pixels, row by row: @{ W; H; Px = int[] } (32-bit ARGB).
function Read-Pixels([string]$path) {
    $bmp = [System.Drawing.Bitmap]::new($path)
    try {
        $rect = [System.Drawing.Rectangle]::new(0, 0, $bmp.Width, $bmp.Height)
        $d = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly,
                           [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
        try {
            $px = New-Object int[] ($bmp.Width * $bmp.Height)
            for ($y = 0; $y -lt $bmp.Height; ++$y) {
                [System.Runtime.InteropServices.Marshal]::Copy([IntPtr]($d.Scan0.ToInt64() + $y * $d.Stride), $px, $y * $bmp.Width, $bmp.Width)
            }
        } finally { $bmp.UnlockBits($d) }
        return @{ W = $bmp.Width; H = $bmp.Height; Px = $px }
    } finally { $bmp.Dispose() }
}
Add-Type -AssemblyName System.Windows.Forms -ErrorAction SilentlyContinue

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

# The pointer goes to the screen's bottom left corner, outside the window, and the window is
# told the mouse left it, so no hover stays behind.
function Park-Mouse([IntPtr]$hwnd) {
    $wa = [System.Windows.Forms.Screen]::PrimaryScreen.WorkingArea
    [CachePx]::SetCursorPos($wa.X, $wa.Y + $wa.Height - 1) | Out-Null
    [SmokeP]::PostMessageW($hwnd, $WM_MOUSELEAVE, [IntPtr]0, [IntPtr]0) | Out-Null
}

# The client area, as a client rect for Capture-Rect.
function Get-ClientRect([IntPtr]$hwnd) {
    $r = New-Object CachePx+RECT
    [CachePx]::GetClientRect($hwnd, [ref]$r) | Out-Null
    return @{ X = 0; Y = 0; W = $r.Right; H = $r.Bottom }
}

# The newest frame-stats line's frame count and full-redraw count: @{N; Full}, or $null.
function Get-FrameStats([string]$trace) {
    $t = Select-String -Path $trace -Pattern 'frames n=(\d+) total=\d+ waits=\d+ full=(\d+)' | Select-Object -Last 1
    if (-not $t) { return $null }
    return @{ N = [int]$t.Matches[0].Groups[1].Value; Full = [int]$t.Matches[0].Groups[2].Value }
}

# Fresh copy of assets with the Ticker layout chosen.
$repo = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$data = Join-Path ([IO.Path]::GetTempPath()) ("glazeline_chrome_cache_" + $PID)
function Reset-Data {
    if (Test-Path $data) { Remove-Item $data -Recurse -Force }
    Copy-Item (Join-Path $repo "assets") $data -Recurse
    Set-Content -Path (Join-Path $data "settings.json") -Value '{"profile":"Ticker"}' -Encoding UTF8 -NoNewline
    $env:GLAZELINE_DATA_DIR = $data
}

$states = @("design", "zone", "brand", "content")

# Boots one process, takes every state, and returns per state the grab paths and the frame
# stats around them, plus the clock's rect in Design.
function Run-Process([string]$which) {
    Reset-Data
    $trace = Join-Path $runDir "$which.log"
    $env:GLAZELINE_FRAME_STATS = "1"
    if ($which -eq "off") { $env:GLAZELINE_CHROME_CACHE = "0" } else { Remove-Item env:GLAZELINE_CHROME_CACHE -ErrorAction SilentlyContinue }
    $ctx = Boot-Editor -ProfileName "Ticker" -TracePath $trace -WindowW $WindowW -WindowH $WindowH -AutoFit -NoOverlay
    $out = @{}
    try {
        $client = Get-ClientRect $ctx.Hwnd
        $zone = Get-ZonePoint -TracePath $trace -Zone "headlines"
        $chrome = @{}
        foreach ($which2 in "brand", "clock") {
            $m = Select-String -Path $trace -Pattern "chrome-rect which=$which2 stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)" | Select-Object -Last 1
            if (-not $m) { throw "no chrome-rect for $which2" }
            $g = $m.Matches[0].Groups
            $chrome[$which2] = @{ X = [int]$g[1].Value; Y = [int]$g[2].Value; W = [int]$g[3].Value; H = [int]$g[4].Value }
        }
        $brand = @{ X = $chrome.brand.X + [int]($chrome.brand.W / 2); Y = $chrome.brand.Y + [int]($chrome.brand.H / 2) }
        $out["clock"] = $chrome.clock
        foreach ($s in $states) {
            switch ($s) {
                "design"  { }
                "zone"    { Click-At -Hwnd $ctx.Hwnd -X $zone.X -Y $zone.Y }
                "brand"   { Click-At -Hwnd $ctx.Hwnd -X $brand.X -Y $brand.Y }
                "content" { Click-At -Hwnd $ctx.Hwnd -X $zone.X -Y $zone.Y; Sync-Editor -Hwnd $ctx.Hwnd
                            Click-EditorMode -Hwnd $ctx.Hwnd -TracePath $trace -Label "Content" }
            }
            Park-Mouse $ctx.Hwnd
            if ($which -eq "on") {
                $mark = Get-TraceMark $trace
                $null = Wait-Trace -TracePath $trace -Pattern 'frames n=\d+ total=\d+ waits=\d+ full=0\b' -Since $mark -TimeoutMs $SETTLE_MS
            } else {
                Sync-Editor -Hwnd $ctx.Hwnd
                $mark = Get-TraceMark $trace   # after the sync: every input is handled
                $null = Wait-Trace -TracePath $trace -Pattern '^\[editor\] input animation done$' -Since $mark -TimeoutMs $SETTLE_MS
            }
            $before = Get-FrameStats $trace
            $paths = @()
            for ($k = 1; $k -le $GRABS; ++$k) {
                $p = Join-Path $runDir ("{0}_{1}_{2}.png" -f $s, $which, $k)
                Capture-Rect -Hwnd $ctx.Hwnd -Rect $client -OutPath $p | Out-Null
                $paths += $p
                Start-Sleep -Milliseconds $GRAB_GAP_MS   # capture window: grabs a fixed time apart
            }
            $mark = Get-TraceMark $trace
            $null = Wait-Trace -TracePath $trace -Pattern 'frames n=\d+ total=\d+ waits=\d+ full=\d+' -Since $mark -TimeoutMs 3000   # one more stats line after the grabs
            $after = Get-FrameStats $trace
            $out[$s] = @{ Paths = $paths; Before = $before; After = $after }
        }
    }
    finally {
        Stop-Editor -Ctx $ctx
        Remove-Item env:GLAZELINE_FRAME_STATS, env:GLAZELINE_CHROME_CACHE -ErrorAction SilentlyContinue
    }
    return $out
}

$saved = $env:GLAZELINE_DATA_DIR
try {
    $on  = Run-Process "on"
    $off = Run-Process "off"
    $designBox = $null

    foreach ($s in $states) {
        $a = $on[$s]; $b = $off[$s]
        Write-Host "-- $s"
        # V0
        $okOn  = $a.Before -and $a.After -and $a.Before.Full -eq 0 -and $a.After.Full -eq 0 -and $a.After.N -gt 0
        $results += Report $okOn ("{0} V0: cache on drew only the strip region (full={1},{2})" -f $s, $a.Before.Full, $a.After.Full)
        $okOff = $b.Before -and $b.After -and $b.After.Full -eq $b.After.N -and $b.After.N -gt 0
        $results += Report $okOff ("{0} V0: cache off drew the whole window (full={1} of {2})" -f $s, $b.After.Full, $b.After.N)

        # V1: what moves, in either process.
        $imgA = @($a.Paths | ForEach-Object { Read-Pixels $_ })
        $imgB = @($b.Paths | ForEach-Object { Read-Pixels $_ })
        $w = $imgA[0].W
        $boxA = [CachePx]::ChangedBox([int[][]]@($imgA | ForEach-Object { ,$_.Px }), $w)
        $boxB = [CachePx]::ChangedBox([int[][]]@($imgB | ForEach-Object { ,$_.Px }), $w)
        $box = $null
        foreach ($bx in @($boxA, $boxB)) {
            if ($null -eq $bx) { continue }
            if ($null -eq $box) { $box = @($bx[0], $bx[1], $bx[2], $bx[3]) }
            else { $box = @([Math]::Min($box[0], $bx[0]), [Math]::Min($box[1], $bx[1]),
                            [Math]::Max($box[2], $bx[2]), [Math]::Max($box[3], $bx[3])) }
        }
        $boxArea = 0
        if ($null -ne $box) {
            $box = @(($box[0] - $MASK_GROW), ($box[1] - $MASK_GROW), ($box[2] + $MASK_GROW), ($box[3] + $MASK_GROW))
            $boxArea = ($box[2] - $box[0]) * ($box[3] - $box[1])
        }
        if ($s -eq "design") { $designBox = $box }
        $results += Report ($null -ne $box -and $boxArea -le $MAX_MASK_FRACTION * $WindowW * $WindowH) `
            ("{0} V1: moving box {1} ({2} px)" -f $s, $(if ($box) { $box -join "," } else { "none (nothing moved)" }), $boxArea)
        if ($null -eq $box -or $null -eq $designBox) { continue }

        # V2. The clock: where Design traced it, moved with the strip in Content mode.
        $dx = 0; $dy = 0
        if ($s -eq "content") { $dx = $box[0] - $designBox[0]; $dy = $box[1] - $designBox[1] }
        $c = $on.clock
        $clockBox = @(($c.X + $dx - $CLOCK_GROW), ($c.Y + $dy - $CLOCK_GROW),
                      ($c.X + $c.W + $dx + $CLOCK_GROW), ($c.Y + $c.H + $dy + $CLOCK_GROW))
        [int[]]$mask = @($box) + @($clockBox)
        $first = ""
        $n = [CachePx]::Compare($imgA[0].Px, $imgB[0].Px, $w, $mask, [ref]$first)
        $results += Report ($n -eq 0) ("{0} V2: pixels outside the moving box and the clock ({1}) that differ: {2} {3}" -f $s, ($clockBox -join ","), $n, $first)
    }
}
finally {
    $env:GLAZELINE_DATA_DIR = $saved
    Remove-Item $data -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
