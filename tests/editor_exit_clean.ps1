# ──────────────────────────────────────────────────────────────────────
# Leaving the editor shows the plain strip at once, with no editor panels over it.
#
# When F3 leaves the editor the window becomes the strip. The editor's panels (top bar, mode
# switch, inspector, status line, tool row, left panel) must be gone on the first plain
# frame; they used to fade out over the small strip window, laid out for its size.
#
# Works on a temporary copy of assets (in tests\_runs) with one layout added: "Exit Strip",
# STRIP_W x STRIP_H, no zones, the brand shown and the clock hidden, so nothing on the plain
# strip moves. Boots the editor with the real placement and Labels off, waits for the panels
# to open, presses F3 and grabs the client area as fast as it can for GRAB_MS, then takes
# the settled plain strip SETTLE_MS later.
#   E1 — the window became the strip: the settled client area is STRIP_W x STRIP_H.
#   E2 — at least MIN_FRAMES grabs were taken at the strip's size, so E3 checks something.
#   E3 — every grab at the strip's size matches the settled strip: no pixel differs by more
#        than LEVEL_TOL in any channel.
# PNGs (the editor before, every grab, the settled strip) go to tests\_runs\editor_exit_clean\.
# Never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "editor_exit_clean"
$runDir    = Join-Path $PSScriptRoot "_runs\$scenarioName"
$tracePath = Join-Path $runDir "trace.log"
if (Test-Path $runDir) { Remove-Item $runDir -Recurse -Force }
New-Item -ItemType Directory -Force $runDir | Out-Null
$results = @()

$STRIP_W = 663
$STRIP_H = 122
$WINDOW_W = 1600
$WINDOW_H = 900
$GRAB_MS    = 300    # how long after F3 the grabs go on
$SETTLE_MS  = 1500
$MIN_FRAMES = 3
$LEVEL_TOL  = 8
$VK_F3      = 0x72

Add-Type -ReferencedAssemblies System.Drawing, System.Drawing.Common, System.Drawing.Primitives, System.Collections, System.Runtime.InteropServices, System.ComponentModel.Primitives, System.Private.Windows.GdiPlus, System.Private.Windows.Core -ErrorAction SilentlyContinue @'
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
public static class ExitGrab {
    [StructLayout(LayoutKind.Sequential)] struct RC { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] struct PT { public int X, Y; }
    [DllImport("user32.dll")] static extern bool GetClientRect(IntPtr h, out RC r);
    [DllImport("user32.dll")] static extern bool ClientToScreen(IntPtr h, ref PT p);
    [DllImport("user32.dll")] static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);

    // The client area as it is on screen now.
    public static Bitmap Grab(IntPtr h) {
        RC r; GetClientRect(h, out r);
        PT p = new PT(); ClientToScreen(h, ref p);
        int w = Math.Max(1, r.R), hh = Math.Max(1, r.B);
        var b = new Bitmap(w, hh, PixelFormat.Format32bppArgb);
        using (var g = Graphics.FromImage(b)) g.CopyFromScreen(p.X, p.Y, 0, 0, new Size(w, hh));
        return b;
    }
    // Posts F3 (down, up), then grabs the client area back to back for ms milliseconds.
    public static List<Bitmap> PressAndGrab(IntPtr h, int vk, int ms) {
        var frames = new List<Bitmap>();
        PostMessageW(h, 0x0100, (IntPtr)vk, IntPtr.Zero);
        PostMessageW(h, 0x0101, (IntPtr)vk, IntPtr.Zero);
        var sw = System.Diagnostics.Stopwatch.StartNew();
        while (sw.ElapsedMilliseconds < ms) frames.Add(Grab(h));
        return frames;
    }
    // Pixels where any channel differs by more than tol; the first one in "first".
    public static int Diff(Bitmap a, Bitmap b, int tol, out string first) {
        first = "";
        var r = new Rectangle(0, 0, a.Width, a.Height);
        var da = a.LockBits(r, ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        var db = b.LockBits(r, ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        int n = 0;
        try {
            byte[] ra = new byte[a.Width * 4], rb = new byte[a.Width * 4];
            for (int y = 0; y < a.Height; ++y) {
                Marshal.Copy(da.Scan0 + y * da.Stride, ra, 0, ra.Length);
                Marshal.Copy(db.Scan0 + y * db.Stride, rb, 0, rb.Length);
                for (int x = 0; x < a.Width; ++x) {
                    int i = x * 4;
                    if (Math.Abs(ra[i] - rb[i]) > tol || Math.Abs(ra[i+1] - rb[i+1]) > tol ||
                        Math.Abs(ra[i+2] - rb[i+2]) > tol) {
                        if (n == 0) first = String.Format("x={0} y={1} grab=#{2:X2}{3:X2}{4:X2} strip=#{5:X2}{6:X2}{7:X2}",
                                                          x, y, ra[i+2], ra[i+1], ra[i], rb[i+2], rb[i+1], rb[i]);
                        ++n;
                    }
                }
            }
        } finally { a.UnlockBits(da); b.UnlockBits(db); }
        return n;
    }
}
'@

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

$data = New-AssetsCopy -Name $scenarioName
Set-Content (Join-Path $data "profiles\exit-strip.json") @"
{
  "name": "Exit Strip",
  "container_width": $STRIP_W,
  "container_height": $STRIP_H,
  "zones": [],
  "profile_layout": { "type": "column", "gap": 4, "children": [] },
  "chrome": { "clock": { "visible": false } }
}
"@ -NoNewline

$savedDataDir = $env:GLAZELINE_DATA_DIR
$frames = $null; $settled = $null
try {
    $ctx = Boot-Editor -ProfileName "Exit Strip" -TracePath $tracePath -WindowW $WINDOW_W -WindowH $WINDOW_H -AutoFit -NoOverlay -DataDir $data
    try {
        $before = [ExitGrab]::Grab($ctx.Hwnd)
        $before.Save((Join-Path $runDir "editor.png"), [System.Drawing.Imaging.ImageFormat]::Png)
        $before.Dispose()
        $frames = [ExitGrab]::PressAndGrab($ctx.Hwnd, $VK_F3, $GRAB_MS)
        Start-Sleep -Milliseconds $SETTLE_MS   # time: the plain strip settles (no test sync outside the editor)
        $settled = [ExitGrab]::Grab($ctx.Hwnd)
    }
    finally { Stop-Editor -Ctx $ctx }

    $settled.Save((Join-Path $runDir "settled.png"), [System.Drawing.Imaging.ImageFormat]::Png)
    $results += Report ($settled.Width -eq $STRIP_W -and $settled.Height -eq $STRIP_H) `
        ("E1: settled client area {0}x{1} (want {2}x{3})" -f $settled.Width, $settled.Height, $STRIP_W, $STRIP_H)

    $atStrip = 0; $bad = @()
    for ($i = 0; $i -lt $frames.Count; ++$i) {
        $f = $frames[$i]
        $f.Save((Join-Path $runDir ("exit_{0:D3}.png" -f $i)), [System.Drawing.Imaging.ImageFormat]::Png)
        if ($f.Width -ne $settled.Width -or $f.Height -ne $settled.Height) { continue }
        ++$atStrip
        $first = ""
        $n = [ExitGrab]::Diff($f, $settled, $LEVEL_TOL, [ref]$first)
        if ($n -gt 0) { $bad += ("#{0}: {1} px ({2})" -f $i, $n, $first) }
    }
    $results += Report ($atStrip -ge $MIN_FRAMES) ("E2: {0} of {1} grabs at the strip's size (want at least {2})" -f $atStrip, $frames.Count, $MIN_FRAMES)
    $results += Report ($atStrip -gt 0 -and $bad.Count -eq 0) `
        ("E3: grabs that differ from the settled strip: {0} {1}" -f $bad.Count, (($bad | Select-Object -First 4) -join "; "))
}
finally {
    if ($frames) { foreach ($f in $frames) { $f.Dispose() } }
    if ($settled) { $settled.Dispose() }
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $data -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
