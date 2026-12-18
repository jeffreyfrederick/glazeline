# ──────────────────────────────────────────────────────────────────────
# Shadows and glows are one smooth blur; glass fills are flat below their top 64 px.
#
# Profile 1, 1920 x 900, real default view (-AutoFit -NoOverlay). Reads the selection-frame,
# left-add and soft-shape test traces and the captured pixels. Never saves.
#   V1 — the window's device can blur: soft shapes are drawn (soft-shapes device ok=1).
#   V2 — footer selected: below its frame the glow fades to the canvas 24 to 28 px out
#        (its blur setting is 26 px).
#   V2b — the glow never ends in an edge: past 20 px no step between neighboring rows is
#        bigger than 1 level, through the end of the 26 px band it is clipped to and beyond.
#   V3 — the glow has no rings: no run of equal pixels wider than 3 px while it is still more
#        than 2 levels over the canvas, and no step between neighbors bigger than 8 levels.
#   V4 — the left panel's fill is flat below its top 64 px: one color from below the Add
#        buttons to near the panel's bottom.
#   V5 — fixed in place: two grabs 0.5 s apart (the glow band and the left panel) are
#        identical, pixel for pixel, and no new blur mask was made between them.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "soft_shadows"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$GLOW_MIN    = 24   # the glow's reach, around its 26 px blur setting
$GLOW_MAX    = 28
$TAIL_FROM   = 20   # rows from here on are the glow's tail
$TAIL_STEP   = 1    # largest level change allowed between neighboring tail rows
$GLOW_ROWS   = 40   # rows measured below the frame (past the glow's reach)
$PLATEAU_MAX = 3    # widest run of equal pixels allowed inside the glow
$PLATEAU_GAIN = 3   # a run only counts while the glow is this many levels over the canvas
$STEP_MAX    = 8    # largest level change allowed between neighboring rows
$BELOW_ADD   = 24   # the flat check starts this far below the Add buttons (past their shadow)
$ABOVE_FOOT  = 40   # and stops this far above the client bottom (past the panel's bottom edge)
$PANEL_COL   = 8    # the column is this far right of the Add row's right end (inside the panel)
$GLOW_WAIT_MS = 3000   # the selection fade (0.18 s) has written its "glow done" line
$QUIET_WAIT_MS = 6000  # the editor went quiet: 2 s after the last message, plus a tick
$STILL_MS    = 500

Add-Type -TypeDefinition @'
using System;
public static class SoftPix {
    // Along column x of a BGRA grab, from row y0 for n rows: the largest channel of a - b.
    public static int[] Gain(byte[] a, byte[] b, int stride, int x, int y0, int n) {
        var g = new int[n];
        for (int i = 0; i < n; ++i) {
            int p = (y0 + i) * stride + x * 4, most = 0;
            for (int c = 0; c < 3; ++c) most = Math.Max(most, Math.Abs(a[p + c] - b[p + c]));
            g[i] = most;
        }
        return g;
    }
    // Rows in the glow: { widest run of equal pixels where gain >= minGain, largest step }.
    public static int[] Rings(byte[] a, int[] gain, int stride, int x, int y0, int n, int minGain) {
        int widest = 0, run = 1, step = 0;
        for (int i = 1; i < n; ++i) {
            int p = (y0 + i) * stride + x * 4, q = p - stride;
            bool same = true;
            for (int c = 0; c < 3; ++c) {
                int d = Math.Abs(a[p + c] - a[q + c]);
                if (d > step) step = d;
                if (d != 0) same = false;
            }
            if (same && gain[i] >= minGain && gain[i - 1] >= minGain) ++run;
            else { widest = Math.Max(widest, run); run = 1; }
        }
        return new int[] { Math.Max(widest, run), step };
    }
    // Column x from row y0 to y1: { distinct pixels, first value, last value } (gray of B).
    public static int[] Flat(byte[] a, int stride, int x, int y0, int y1) {
        var seen = new System.Collections.Generic.HashSet<int>();
        for (int y = y0; y < y1; ++y) {
            int p = y * stride + x * 4;
            seen.Add(a[p] | (a[p + 1] << 8) | (a[p + 2] << 16));
        }
        return new int[] { seen.Count, a[y0 * stride + x * 4 + 2], a[(y1 - 1) * stride + x * 4 + 2] };
    }
    public static int Differ(byte[] a, byte[] b) {
        int n = 0;
        for (int i = 0; i < a.Length; ++i) if (a[i] != b[i]) ++n;
        return n;
    }
}
'@ -ErrorAction SilentlyContinue

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Last-Trace([string]$pattern) {
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pattern) { $m = $Matches.Clone() } }
    return $m
}
function Count-Trace([string]$pattern) {
    return @(Get-Content $tracePath | Where-Object { $_ -match $pattern }).Count
}
# The whole client area as BGRA bytes: @{ W; H; Stride; Bytes }.
function Grab-Client {
    $wr = New-Object SmokeP+RECT
    [SmokeP]::GetWindowRect($ctx.Hwnd, [ref]$wr) | Out-Null
    $o = New-Object SmokeP+POINT
    [SmokeP]::ClientToScreen($ctx.Hwnd, [ref]$o) | Out-Null
    $border = $o.X - $wr.Left
    $w = $wr.Right - $o.X - $border
    $h = $wr.Bottom - $o.Y - $border
    $bmp = New-Object System.Drawing.Bitmap $w, $h, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $gr = [System.Drawing.Graphics]::FromImage($bmp)
    try {
        $gr.CopyFromScreen($o.X, $o.Y, 0, 0, [System.Drawing.Size]::new($w, $h))
        $data = $bmp.LockBits([System.Drawing.Rectangle]::new(0, 0, $w, $h),
                              [System.Drawing.Imaging.ImageLockMode]::ReadOnly, $bmp.PixelFormat)
        $bytes = New-Object byte[] ($data.Stride * $h)
        [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0, $bytes, 0, $bytes.Length)
        $stride = $data.Stride
        $bmp.UnlockBits($data)
    } finally { $gr.Dispose(); $bmp.Dispose() }
    return @{ W = $w; H = $h; Stride = $stride; Bytes = $bytes }
}
# The bytes of rows y0..y1 between columns x0..x1 of a grab (for the still check).
function Cut($g, $x0, $y0, $x1, $y1) {
    $w = ($x1 - $x0) * 4
    $out = New-Object byte[] ($w * ($y1 - $y0))
    for ($y = $y0; $y -lt $y1; ++$y) {
        [Array]::Copy($g.Bytes, $y * $g.Stride + $x0 * 4, $out, ($y - $y0) * $w, $w)
    }
    return ,$out
}

$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowW 1920 -WindowH 900 -AutoFit -NoOverlay
try {
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd
    # The whole window is grabbed: wait until every fade any input started (the panels opening,
    # hover, selection) is over. The mark comes after the sync, so every input is handled.
    $m = Get-TraceMark $tracePath
    $null = Wait-Trace -TracePath $tracePath -Pattern '^\[editor\] input animation done$' -Since $m -TimeoutMs $QUIET_WAIT_MS

    # V1
    $dev = Last-Trace '\[editor\] soft-shapes device ok=(\d)'
    $results += Report ($null -ne $dev -and $dev[1] -eq "1") ("V1: soft shapes on the window's device: {0}" -f $(if ($dev) { $dev[1] } else { "no trace" }))

    $base = Grab-Client

    # V4 (no selection, pointer off the panel)
    $add = Last-Trace '\[editor\] left-add label="Container" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    if ($null -eq $add) { throw "no left-add trace" }
    $col = [int]$add[1] + [int]$add[3] + $PANEL_COL
    $y0 = [int]$add[2] + [int]$add[4] + $BELOW_ADD
    $y1 = $base.H - $ABOVE_FOOT
    $flat = [SoftPix]::Flat($base.Bytes, $base.Stride, $col, $y0, $y1)
    $results += Report ($flat[0] -eq 1) ("V4: left panel fill at x={0}, y {1}..{2}: {3} distinct colors (top {4}, bottom {5})" -f $col, $y0, $y1, $flat[0], $flat[1], $flat[2])

    # V2, V3
    $m = Get-TraceMark $tracePath
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "footer" | Out-Null
    $null = Wait-Trace -TracePath $tracePath -Pattern '^\[editor\] glow done which=select t=1$' -Since $m -TimeoutMs $GLOW_WAIT_MS
    $f = Last-Trace '\[editor\] selection-frame x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    if ($null -eq $f) { throw "no selection-frame trace" }
    $fx = [int]$f[1] + [int]([int]$f[3] / 2)
    $top = [int]$f[2] + [int]$f[4] + 1          # first row past the frame's line
    $masks = Count-Trace '\[editor\] soft-mask new '
    $sel = Grab-Client
    $gain = [SoftPix]::Gain($sel.Bytes, $base.Bytes, $sel.Stride, $fx, $top, $GLOW_ROWS)
    $reach = 0
    for ($i = 0; $i -lt $GLOW_ROWS; ++$i) { if ($gain[$i] -gt 0) { $reach = $i + 1 } }
    $results += Report ($reach -ge $GLOW_MIN -and $reach -le $GLOW_MAX) ("V2: glow below footer reaches {0} px (setting 26, allowed {1} to {2}); first rows +{3} +{4} +{5}" -f $reach, $GLOW_MIN, $GLOW_MAX, $gain[0], $gain[1], $gain[2])
    $tailStep = 0
    for ($i = $TAIL_FROM; $i -lt $GLOW_ROWS - 1; ++$i) { $tailStep = [Math]::Max($tailStep, [Math]::Abs($gain[$i] - $gain[$i + 1])) }
    $tail = ($gain[$TAIL_FROM..($GLOW_ROWS - 10)] | ForEach-Object { "+$_" }) -join " "
    $results += Report ($tailStep -le $TAIL_STEP) ("V2b: tail from {0} px: {1}; largest step {2} (at most {3})" -f $TAIL_FROM, $tail, $tailStep, $TAIL_STEP)
    $rings = [SoftPix]::Rings($sel.Bytes, $gain, $sel.Stride, $fx, $top, [Math]::Max(2, $reach), $PLATEAU_GAIN)
    $results += Report ($rings[0] -le $PLATEAU_MAX -and $rings[1] -le $STEP_MAX) ("V3: widest flat run {0} px (at most {1}), largest step {2} levels (at most {3})" -f $rings[0], $PLATEAU_MAX, $rings[1], $STEP_MAX)

    # V5
    Start-Sleep -Milliseconds $STILL_MS   # capture window
    $sel2 = Grab-Client
    $glowA = Cut $sel  ([int]$f[1]) $top ([int]$f[1] + [int]$f[3]) ($top + $GLOW_ROWS)
    $glowB = Cut $sel2 ([int]$f[1]) $top ([int]$f[1] + [int]$f[3]) ($top + $GLOW_ROWS)
    $panelA = Cut $sel  0 ([int]$add[2]) ($col + $PANEL_COL) $y1
    $panelB = Cut $sel2 0 ([int]$add[2]) ($col + $PANEL_COL) $y1
    $diff = ([SoftPix]::Differ($glowA, $glowB)) + ([SoftPix]::Differ($panelA, $panelB))
    $newMasks = (Count-Trace '\[editor\] soft-mask new ') - $masks
    $results += Report ($diff -eq 0 -and $newMasks -eq 0) ("V5: two grabs {0} ms apart: {1} bytes differ; masks made between them {2}" -f $STILL_MS, $diff, $newMasks)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
