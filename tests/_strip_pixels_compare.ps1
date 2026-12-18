# ──────────────────────────────────────────────────────────────────────
# The plain strip (no editor) must look exactly the same from two builds, for every layout
# in tests\fixtures\data (the fixtures and the copies of the shipped layouts).
#
# For each layout and each build: copies the fixture data to tests\_runs, picks the layout in
# settings.json, starts the build with no editor or trace switches, puts the window topmost
# at a fixed spot and grabs its client area kGrabCount times, kGrabStepMs apart, from
# kFirstGrabMs after the window shows (a ticker holds still for about 3 s after launch). The
# last grab of each build is compared. Only the clock's own rect may differ (its time text can
# tick between the two runs); it is found in build B's layout dump at the window's client size
# (the widget=clock leaf).
#   still   both builds held still over every grab: 0 differing pixels outside the clock.
#   moving  some content moved within a build (a fixture whose text runs from the start, or a
#           marquee): the pixels that changed between any two grabs of either build are left
#           out too, and 0 differing pixels in the rest is a pass. The report says how many
#           pixels were left out.
#
# Not part of the suite (leading underscore): it needs two builds. The lock wrapper passes no
# arguments, so the builds come from the environment:
#   $env:STRIP_CMP_EXE_A  default build\glazeline_step1.exe
#   $env:STRIP_CMP_EXE_B  default build\glazeline.exe
#   $env:STRIP_CMP_ONLY   optional: one layout name
# Pictures and a summary go to tests\_runs\strip_pixels_compare.
# ──────────────────────────────────────────────────────────────────────
$ErrorActionPreference = "Stop"

$exeA = if ($env:STRIP_CMP_EXE_A) { $env:STRIP_CMP_EXE_A } else { Join-Path $PSScriptRoot "..\build\glazeline_step1.exe" }
$exeB = if ($env:STRIP_CMP_EXE_B) { $env:STRIP_CMP_EXE_B } else { Join-Path $PSScriptRoot "..\build\glazeline.exe" }
$exeA = (Resolve-Path $exeA).Path
$exeB = (Resolve-Path $exeB).Path
$out  = Join-Path $PSScriptRoot "_runs\strip_pixels_compare"
if (Test-Path $out) { Remove-Item $out -Recurse -Force }
New-Item -ItemType Directory $out | Out-Null

$kFirstGrabMs = 900      # the window has drawn its first frames
$kGrabStepMs  = 300
$kGrabCount   = 6        # the last at 2400 ms, inside the start hold
$kWinX = 0; $kWinY = 200  # the same spot for every run

Add-Type -AssemblyName System.Drawing
Add-Type -ReferencedAssemblies System.Drawing.Common, System.Drawing.Primitives @'
using System; using System.Runtime.InteropServices; using System.Drawing; using System.Drawing.Imaging;
public static class StripCmp {
    [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint f);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
    static int[] Pixels(Bitmap b) {
        var d = b.LockBits(new Rectangle(0, 0, b.Width, b.Height), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        var px = new int[b.Width * b.Height];
        for (int y = 0; y < b.Height; ++y) Marshal.Copy(d.Scan0 + y * d.Stride, px, y * b.Width, b.Width);
        b.UnlockBits(d);
        return px;
    }
    // Marks in `moving` every pixel that differs between a and b (same size); returns how many.
    public static long AddMotion(bool[] moving, Bitmap a, Bitmap b) {
        int[] pa = Pixels(a), pb = Pixels(b); long n = 0;
        for (int i = 0; i < pa.Length; ++i) if (pa[i] != pb[i]) { ++n; moving[i] = true; }
        return n;
    }
    public static long Count(bool[] m) { long n = 0; foreach (bool v in m) if (v) ++n; return n; }
    // Differing pixels outside [mx0,mx1) x [my0,my1) and not marked in `moving`; inMask counts
    // those inside the clock rect, skipped those left out as moving; bounding box in box.
    public static long Diff(Bitmap a, Bitmap b, int mx0, int my0, int mx1, int my1, bool[] moving,
                            out long inMask, out long skipped, int[] box) {
        inMask = 0; skipped = 0; box[0] = int.MaxValue; box[1] = int.MaxValue; box[2] = -1; box[3] = -1;
        if (a.Width != b.Width || a.Height != b.Height) return -1;
        int[] pa = Pixels(a), pb = Pixels(b); long n = 0;
        for (int y = 0; y < a.Height; ++y) for (int x = 0; x < a.Width; ++x) {
            int i = y * a.Width + x;
            if (pa[i] == pb[i]) continue;
            if (x >= mx0 && x < mx1 && y >= my0 && y < my1) { ++inMask; continue; }
            if (moving[i]) { ++skipped; continue; }
            ++n;
            if (x < box[0]) box[0] = x; if (y < box[1]) box[1] = y;
            if (x > box[2]) box[2] = x; if (y > box[3]) box[3] = y;
        }
        return n;
    }
}
'@
[StripCmp]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null   # per-monitor v2

foreach ($v in "GLAZELINE_EDITOR_MODE","GLAZELINE_INSPECTOR_TRACE","GLAZELINE_TRACE_LOG","GLAZELINE_DEBUG_OVERLAY",
               "GLAZELINE_TEST_NO_AUTOFIT","GLAZELINE_DEVELOPER_VIEW","GLAZELINE_LAYOUT_DUMP_DIR",
               "GLAZELINE_LAYOUT_DUMP_CONFIG","GLAZELINE_PROFILE_DUMP_LOG","GLAZELINE_LAYOUT_SANDBOX",
               "GLAZELINE_COLORS_PATH","GLAZELINE_CHROME_CACHE","GLAZELINE_FRAME_STATS",
               "GLAZELINE_LAYOUT_DUMP_W","GLAZELINE_LAYOUT_DUMP_H") {
    Remove-Item "env:$v" -ErrorAction SilentlyContinue
}
$savedData = $env:GLAZELINE_DATA_DIR
$fixtures = Join-Path $PSScriptRoot "fixtures\data"

# The layout names, from build B's dump.
function Dump-At([string]$dir, [int]$w, [int]$h) {
    if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
    New-Item -ItemType Directory $dir | Out-Null
    $env:GLAZELINE_DATA_DIR = $fixtures
    $env:GLAZELINE_LAYOUT_DUMP_DIR = $dir
    if ($w -gt 0) { $env:GLAZELINE_LAYOUT_DUMP_W = "$w"; $env:GLAZELINE_LAYOUT_DUMP_H = "$h" }
    try { & $exeB | Out-Null }
    finally { Remove-Item env:GLAZELINE_LAYOUT_DUMP_DIR, env:GLAZELINE_LAYOUT_DUMP_W, env:GLAZELINE_LAYOUT_DUMP_H -ErrorAction SilentlyContinue }
}
$names = @()
Dump-At (Join-Path $out "dump_default") 0 0
foreach ($f in Get-ChildItem (Join-Path $out "dump_default") -Filter *.txt) {
    $first = Get-Content $f.FullName -TotalCount 1
    if ($first -match '^profile: (.+)$') { $names += $Matches[1] }
}
if ($env:STRIP_CMP_ONLY) { $names = @($names | Where-Object { $_ -eq $env:STRIP_CMP_ONLY }) }

function Grab-Strip([string]$exe, [string]$name, [string]$tag) {
    $data = Join-Path $out "data_$tag"
    if (Test-Path $data) { Remove-Item $data -Recurse -Force }
    Copy-Item $fixtures $data -Recurse
    Set-Content (Join-Path $data "settings.json") ('{"profile":"' + $name + '"}') -NoNewline -Encoding UTF8
    $env:GLAZELINE_DATA_DIR = $data
    $p = Start-Process -FilePath $exe -PassThru
    try {
        $h = [IntPtr]::Zero
        for ($i = 0; $i -lt 100 -and $h -eq [IntPtr]::Zero; ++$i) { Start-Sleep -Milliseconds 50; $p.Refresh(); $h = $p.MainWindowHandle }
        if ($h -eq [IntPtr]::Zero) { throw "no window for $name ($tag)" }
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        [StripCmp]::SetWindowPos($h, [IntPtr](-1), $kWinX, $kWinY, 0, 0, 0x0001 -bor 0x0010) | Out-Null   # topmost, no size, no activate
        $grabs = @()
        for ($k = 0; $k -lt $kGrabCount; ++$k) {
            $at = $kFirstGrabMs + $k * $kGrabStepMs
            while ($sw.ElapsedMilliseconds -lt $at) { Start-Sleep -Milliseconds 5 }
            $c = New-Object StripCmp+RECT; [StripCmp]::GetClientRect($h, [ref]$c) | Out-Null
            $pt = New-Object StripCmp+POINT; [StripCmp]::ClientToScreen($h, [ref]$pt) | Out-Null
            $bmp = New-Object System.Drawing.Bitmap $c.Right, $c.Bottom
            $g = [System.Drawing.Graphics]::FromImage($bmp)
            $g.CopyFromScreen($pt.X, $pt.Y, 0, 0, [System.Drawing.Size]::new($c.Right, $c.Bottom))
            $g.Dispose(); $grabs += $bmp
        }
        return $grabs
    } finally {
        if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
        Start-Sleep -Milliseconds 300
    }
}

$dumpCache = @{}
$fails = 0; $lines = @()
foreach ($name in $names) {
    $safe = ($name -replace '[^A-Za-z0-9]+', '_')
    $a = Grab-Strip $exeA $name "a"
    $b = Grab-Strip $exeB $name "b"
    $la = $a[$a.Count - 1]; $lb = $b[$b.Count - 1]
    $la.Save((Join-Path $out "${safe}_a.png"), [System.Drawing.Imaging.ImageFormat]::Png)
    $lb.Save((Join-Path $out "${safe}_b.png"), [System.Drawing.Imaging.ImageFormat]::Png)
    $w = $lb.Width; $hh = $lb.Height
    # The clock's rect at this client size (build B's dump).
    $key = "${w}x${hh}"
    if (-not $dumpCache.ContainsKey($key)) {
        $dir = Join-Path $out "dump_$key"
        Dump-At $dir $w $hh
        $dumpCache[$key] = $dir
    }
    $mask = @(0, 0, 0, 0)
    $dumpFile = Get-ChildItem $dumpCache[$key] -Filter *.txt | Where-Object { (Get-Content $_.FullName -TotalCount 1) -eq "profile: $name" } | Select-Object -First 1
    if ($dumpFile) {
        $cl = Select-String -Path $dumpFile.FullName -Pattern 'widget=clock outer=([-\d.]+),([-\d.]+),([-\d.]+),([-\d.]+)' | Select-Object -First 1
        if ($cl) {
            $g = $cl.Matches[0].Groups
            $mask = @([int][double]$g[1].Value, [int][double]$g[2].Value,
                      [int]([double]$g[1].Value + [double]$g[3].Value), [int]([double]$g[2].Value + [double]$g[4].Value))
        }
    }
    # Pixels that changed between any two grabs within either build (the clock's ticking
    # included; it is masked anyway).
    $moving = New-Object bool[] ($w * $hh)
    $sizesOk = $true
    foreach ($set in @($a, $b)) {
        foreach ($f in $set) { if ($f.Width -ne $w -or $f.Height -ne $hh) { $sizesOk = $false } }
        if (-not $sizesOk) { break }
        for ($i = 0; $i -lt $set.Count; ++$i) { for ($j = $i + 1; $j -lt $set.Count; ++$j) {
            [StripCmp]::AddMotion($moving, $set[$i], $set[$j]) | Out-Null } }
    }
    $movingPx = if ($sizesOk) { [StripCmp]::Count($moving) } else { -1 }
    $box = New-Object int[] 4; $inMask = [long]0; $skipped = [long]0
    $n = if ($sizesOk) { [StripCmp]::Diff($la, $lb, $mask[0], $mask[1], $mask[2], $mask[3], $moving, [ref]$inMask, [ref]$skipped, $box) } else { -1 }
    foreach ($bm in $a + $b) { $bm.Dispose() }
    $ok = ($n -eq 0)
    if (-not $ok) { $fails++ }
    $kind = if ($movingPx -eq 0) { "still" } else { "moving" }
    $where = if ($n -gt 0) { " at x {0}-{1}, y {2}-{3}" -f $box[0], $box[2], $box[1], $box[3] } else { "" }
    $line = "  {0}  [{1}] {2} ({3}x{4}): {5} px differ outside the clock and moving content{6}; {7} inside the clock rect x {8}-{9}; {10} px moved within the builds ({11} of them differ)" -f `
        ($(if ($ok) { "PASS" } else { "FAIL" })), $kind, $name, $w, $hh, $n, $where, $inMask, $mask[0], $mask[2], $movingPx, $skipped
    Write-Output $line; $lines += $line
}
$env:GLAZELINE_DATA_DIR = $savedData
Remove-Item (Join-Path $out "data_a"), (Join-Path $out "data_b") -Recurse -Force -ErrorAction SilentlyContinue

$sum = if ($fails -eq 0) { "PASS: strip_pixels_compare -- $($names.Count) layouts, 0 px differ outside the clock" }
       else { "FAIL: strip_pixels_compare -- $fails of $($names.Count) layouts differ" }
$lines += $sum
$lines += "A: $exeA"; $lines += "B: $exeB"
$lines | Set-Content (Join-Path $out "summary.txt") -Encoding UTF8
Write-Output $sum
if ($fails -eq 0) { exit 0 } else { exit 1 }
