# Frame timing and CPU at rest, for comparing two builds. Not a suite scenario (leading
# underscore): run it by hand, through the GUI lock.
#
#   pwsh -NoProfile -File tests\_perf_frames.ps1 -Exe <glazeline.exe> -Label <name> [-Out <dir>]
#        [-Assets <assets dir>] [-Runs 3] [-Seconds 30] [-SettleSec 5]
#
# Every parameter can also come from the environment, for wrappers that pass no arguments:
# GLAZELINE_PERF_EXE, GLAZELINE_PERF_LABEL, GLAZELINE_PERF_OUT, GLAZELINE_PERF_ASSETS,
# GLAZELINE_PERF_RUNS, GLAZELINE_PERF_SECONDS.
#
# Assets default to the exe's own tree (<tree>\build\glazeline.exe -> <tree>\assets) and are
# copied to a temporary data folder; the original is never touched. Shipped Ticker layout.
# Four cases, each after a settle with the mouse off the window:
#   a  Design, nothing selected      (editor, 1920x1000, strip fitted, Overlay off)
#   b  Design, the headlines zone selected
#   c  Content mode on headlines
#   d  The plain strip scrolling     (no editor, the layout's own window size)
#
# Each run starts fresh processes and makes two passes:
#   CPU pass     CPU = the process's TotalProcessorTime delta over the window, as a percent of
#                one core; fps from GLAZELINE_FRAME_STATS; GPU 3D % from the GPU Engine counters.
#   Timing pass  GLAZELINE_PERF=1 makes the app append one "frame:" line per frame to
#                content.gzl.perf.log after EndDraw. A thread here polls that file every
#                millisecond (high-resolution waitable timer) and stamps each new line, so a
#                frame interval is the time between two frame ends, within about 1 ms. The
#                per-frame file write costs the app a little CPU, so this pass's CPU is kept
#                apart (cpu_timing in the JSON) and the CPU column comes from the CPU pass.
# render_p50/p99 in the JSON and CSV are the app's own Render() time, which includes waiting
# for the vertical blank in EndDraw, so near 16.7 ms on a 60 Hz display is normal.
# "other" is the rest of the machine's CPU during the window (all processes but this one, in
# percent of one core): a run with a high "other" was disturbed.
# Output: <Out>\<Label>.txt (table), <Label>.json (every run), <Label>.csv (medians).
param(
    [string]$Exe,
    [string]$Label,
    [string]$Out,
    [string]$Assets,
    [int]$Runs = 0,
    [int]$Seconds = 0,
    [int]$SettleSec = 5,
    [string]$Profile = "Ticker"
)
$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
. (Join-Path $here "_helpers.ps1")

if (-not $Exe)    { $Exe = $env:GLAZELINE_PERF_EXE }
if (-not $Exe)    { $Exe = Join-Path $here "..\build\glazeline.exe" }
$Exe = (Resolve-Path $Exe).Path
if (-not $Label)  { $Label = $env:GLAZELINE_PERF_LABEL }
if (-not $Label)  { $Label = "unlabeled" }
if (-not $Out)    { $Out = $env:GLAZELINE_PERF_OUT }
if (-not $Out)    { $Out = Join-Path $here "_runs\perf_frames" }
if (-not $Assets) { $Assets = $env:GLAZELINE_PERF_ASSETS }
if (-not $Assets) { $Assets = Join-Path (Split-Path -Parent (Split-Path -Parent $Exe)) "assets" }
$Assets = (Resolve-Path $Assets).Path
if ($Runs -le 0)    { $Runs = if ($env:GLAZELINE_PERF_RUNS) { [int]$env:GLAZELINE_PERF_RUNS } else { 3 } }
if ($Seconds -le 0) { $Seconds = if ($env:GLAZELINE_PERF_SECONDS) { [int]$env:GLAZELINE_PERF_SECONDS } else { 30 } }
New-Item -ItemType Directory -Force $Out | Out-Null
$work = Join-Path $Out ($Label + "_files")
New-Item -ItemType Directory -Force $work | Out-Null

Add-Type @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

public static class PerfF {
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("kernel32.dll")] static extern bool GetSystemTimes(out long idle, out long kernel, out long user);
    // Busy and total CPU time of the whole machine, in 100 ns units summed over all cores.
    public static long[] SystemTimes() {
        long i, k, u; GetSystemTimes(out i, out k, out u);
        return new long[] { k + u - i, k + u };
    }
}

// Stamps each "frame:" line the app appends to its perf log.
public sealed class FrameWatch {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    static extern IntPtr CreateWaitableTimerExW(IntPtr attr, string name, uint flags, uint access);
    [DllImport("kernel32.dll")]
    static extern bool SetWaitableTimer(IntPtr h, ref long due, int period, IntPtr fn, IntPtr arg, bool resume);
    [DllImport("kernel32.dll")] static extern uint WaitForSingleObject(IntPtr h, uint ms);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    const uint HIGH_RESOLUTION = 0x2, TIMER_ALL_ACCESS = 0x1F0003;
    const long POLL_100NS = 10000;   // 1 ms

    readonly string path;
    volatile bool stop;
    Thread thread;
    public readonly List<double> EndMs = new List<double>();     // stopwatch ms at each frame end
    public readonly List<double> RenderMs = new List<double>();  // the app's own "total=" per frame
    public int Merged;          // polls that found more than one new frame
    public bool HighRes;
    public double StartMs, StopMs;

    public FrameWatch(string path) { this.path = path; }

    public void Start() {
        thread = new Thread(Run) { IsBackground = true, Priority = ThreadPriority.AboveNormal };
        thread.Start();
    }
    public void Stop() { StopMs = Now(); stop = true; thread.Join(); }

    static double Now() { return Stopwatch.GetTimestamp() * 1000.0 / Stopwatch.Frequency; }

    void Run() {
        IntPtr timer = CreateWaitableTimerExW(IntPtr.Zero, null, HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        HighRes = timer != IntPtr.Zero;
        FileStream fs = null;
        try {
            fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            fs.Seek(0, SeekOrigin.End);   // only frames from now on
            StartMs = Now();
            var pending = new StringBuilder();
            var buf = new byte[65536];
            while (!stop) {
                if (HighRes) { long due = -POLL_100NS; SetWaitableTimer(timer, ref due, 0, IntPtr.Zero, IntPtr.Zero, false); WaitForSingleObject(timer, 100); }
                else Thread.Sleep(1);
                int n;
                bool any = false;
                while ((n = fs.Read(buf, 0, buf.Length)) > 0) { pending.Append(Encoding.ASCII.GetString(buf, 0, n)); any = true; }
                if (!any) continue;
                double t = Now();
                string s = pending.ToString();
                int last = s.LastIndexOf('\n');
                if (last < 0) continue;
                int found = 0;
                foreach (string line in s.Substring(0, last).Split('\n')) {
                    if (!line.StartsWith("frame:")) continue;
                    ++found;
                    EndMs.Add(t);
                    int k = line.IndexOf(" total=");
                    double r = double.NaN;
                    if (k >= 0) {
                        int e = line.IndexOf("ms", k);
                        if (e > k) double.TryParse(line.Substring(k + 7, e - k - 7), System.Globalization.NumberStyles.Float,
                                                   System.Globalization.CultureInfo.InvariantCulture, out r);
                    }
                    RenderMs.Add(r);
                }
                if (found > 1) ++Merged;
                pending.Clear();
                pending.Append(s.Substring(last + 1));
            }
        }
        finally {
            if (fs != null) fs.Dispose();
            if (timer != IntPtr.Zero) CloseHandle(timer);
        }
    }
}
'@ -ErrorAction SilentlyContinue
Add-Type -AssemblyName System.Windows.Forms -ErrorAction SilentlyContinue

$WindowW = 1920; $WindowH = 1000
$WM_MOUSELEAVE = 0x02A3
$data = Join-Path ([IO.Path]::GetTempPath()) ("glazeline_perf_frames_" + $PID)
$cores = [Environment]::ProcessorCount

function Reset-Data {
    if (Test-Path $data) { Remove-Item $data -Recurse -Force }
    Copy-Item $Assets $data -Recurse
    Remove-Item (Join-Path $data "*.perf.log") -Force -ErrorAction SilentlyContinue
    Set-Content -Path (Join-Path $data "settings.json") -Value "{`"profile`":`"$Profile`"}" -Encoding UTF8 -NoNewline
    $env:GLAZELINE_DATA_DIR = $data
}

function Get-PerfLog {
    $f = Get-ChildItem $data -Filter "*.perf.log" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($f) { return $f.FullName } else { return $null }
}

# The pointer goes to the screen's bottom-left corner, outside the window, and the window is
# told the mouse left it, so no hover state stays behind.
function Park-Mouse([IntPtr]$hwnd) {
    $wa = [System.Windows.Forms.Screen]::PrimaryScreen.WorkingArea
    [PerfF]::SetCursorPos($wa.X, $wa.Y + $wa.Height - 1) | Out-Null
    [SmokeP]::PostMessageW($hwnd, $WM_MOUSELEAVE, [IntPtr]0, [IntPtr]0) | Out-Null
}

# $mode: "trace" (positions), "cpu" or "timing". $editor: editor at 1920x1000, or the plain strip.
function Start-Glazeline([string]$tracePath, [string]$mode, [bool]$editor) {
    Remove-Item env:GLAZELINE_DEBUG_OVERLAY, env:GLAZELINE_TEST_NO_AUTOFIT, env:GLAZELINE_DEVELOPER_VIEW,
                env:GLAZELINE_INSPECTOR_TRACE, env:GLAZELINE_FRAME_STATS, env:GLAZELINE_PERF,
                env:GLAZELINE_EDITOR_MODE -ErrorAction SilentlyContinue
    if ($editor) { $env:GLAZELINE_EDITOR_MODE = "1" }
    if ($mode -eq "trace") { $env:GLAZELINE_INSPECTOR_TRACE = "1" }
    else                   { $env:GLAZELINE_FRAME_STATS = "1" }
    if ($mode -eq "timing") { $env:GLAZELINE_PERF = "1" }
    if (Test-Path $tracePath) { Remove-Item $tracePath -Force }
    $env:GLAZELINE_TRACE_LOG = $tracePath
    $proc = Start-Process -FilePath $Exe -PassThru
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 80; ++$i) {
        Start-Sleep -Milliseconds 100
        $hwnd = [SmokeWin]::FindForProcess("GlazelineTicker", [uint32]$proc.Id)
        if ($hwnd -ne [IntPtr]::Zero) { break }
    }
    if ($hwnd -eq [IntPtr]::Zero) { Stop-Process -Id $proc.Id -Force; throw "window did not appear" }
    if ($editor) {
        $wa = [System.Windows.Forms.Screen]::PrimaryScreen.WorkingArea
        [SmokeP]::MoveWindow($hwnd, $wa.X + 80, $wa.Y + 80, $WindowW, $WindowH, $true) | Out-Null
    }
    Request-Foreground -Hwnd $hwnd
    Start-Sleep -Milliseconds 1500
    return @{ Proc = $proc; Hwnd = $hwnd }
}

function Stop-Glazeline($g) {
    if ($g -and $g.Proc -and -not $g.Proc.HasExited) { Stop-Process -Id $g.Proc.Id -Force -ErrorAction SilentlyContinue }
    Start-Sleep -Milliseconds 300
    foreach ($v in "GLAZELINE_EDITOR_MODE", "GLAZELINE_INSPECTOR_TRACE", "GLAZELINE_TRACE_LOG",
                   "GLAZELINE_FRAME_STATS", "GLAZELINE_PERF") {
        Remove-Item "env:$v" -ErrorAction SilentlyContinue
    }
}

function Pct([double[]]$sorted, [double]$p) {
    if ($sorted.Count -eq 0) { return $null }
    $i = [int][Math]::Ceiling($p / 100 * $sorted.Count) - 1
    return $sorted[[Math]::Max(0, [Math]::Min($sorted.Count - 1, $i))]
}

# One measurement window. In the timing pass the frame watcher runs; in the CPU pass the GPU
# counters are sampled (Get-Counter also paces the window).
function Measure-Window($g, [string]$tracePath, [string]$mode) {
    $p = Get-Process -Id $g.Proc.Id
    $linesBefore = @(Get-Content $tracePath -ErrorAction SilentlyContinue).Count
    $watch = $null
    if ($mode -eq "timing") {
        $log = Get-PerfLog
        if (-not $log) { throw "no perf log in $data" }
        $watch = [FrameWatch]::new($log)
        $watch.Start()
    }
    $sys0 = [PerfF]::SystemTimes()
    $t0 = $p.TotalProcessorTime
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $gpu = $null
    if ($mode -eq "cpu") {
        try {
            $path = "\GPU Engine(pid_$($g.Proc.Id)_*engtype_3D)\Utilization Percentage"
            $samples = Get-Counter -Counter $path -SampleInterval 5 -MaxSamples ([int]($Seconds / 5)) -ErrorAction Stop
            $sums = foreach ($s in $samples) { ($s.CounterSamples | Measure-Object -Property CookedValue -Sum).Sum }
            $gpu = ($sums | Measure-Object -Average).Average
        } catch { $gpu = $null }
    }
    $left = $Seconds * 1000 - $sw.ElapsedMilliseconds
    if ($left -gt 0) { Start-Sleep -Milliseconds $left }
    $p.Refresh()
    $elapsedMs = $sw.Elapsed.TotalMilliseconds
    $cpu = ($p.TotalProcessorTime - $t0).TotalMilliseconds / $elapsedMs * 100
    $sys1 = [PerfF]::SystemTimes()
    if ($watch) { $watch.Stop() }
    $busyCores = ($sys1[0] - $sys0[0]) / [double]($sys1[1] - $sys0[1]) * $cores
    $other = [Math]::Max(0, $busyCores * 100 - $cpu)

    $fps = $null
    $lines = @(Get-Content $tracePath -ErrorAction SilentlyContinue)
    $ns = @()
    for ($i = $linesBefore; $i -lt $lines.Count; ++$i) {
        if ($lines[$i] -match 'frames n=(\d+)') { $ns += [int]$Matches[1] }
    }
    if ($ns.Count -gt 0) { $fps = ($ns | Measure-Object -Average).Average }

    $r = [ordered]@{ cpu = $cpu; other = $other; fps_stats = $fps; gpu3d = $gpu }
    if ($watch) {
        $ends = $watch.EndMs.ToArray()
        $iv = @()
        for ($i = 1; $i -lt $ends.Count; ++$i) { $iv += ($ends[$i] - $ends[$i - 1]) }
        $sorted = [double[]]@($iv | Sort-Object)
        $rend = [double[]]@($watch.RenderMs.ToArray() | Where-Object { -not [double]::IsNaN($_) } | Sort-Object)
        $span = $watch.StopMs - $watch.StartMs
        $r.frames      = $ends.Count
        $r.fps         = if ($span -gt 0) { $ends.Count / ($span / 1000) } else { $null }
        $r.iv_mean     = if ($sorted.Count) { ($sorted | Measure-Object -Average).Average } else { $null }
        $r.iv_p50      = Pct $sorted 50
        $r.iv_p95      = Pct $sorted 95
        $r.iv_p99      = Pct $sorted 99
        $r.iv_max      = if ($sorted.Count) { $sorted[-1] } else { $null }
        $r.over20      = @($sorted | Where-Object { $_ -gt 20 }).Count
        $r.over33      = @($sorted | Where-Object { $_ -gt 33 }).Count
        $r.render_p50  = Pct $rend 50
        $r.render_p99  = Pct $rend 99
        $r.merged_polls = $watch.Merged
        $r.high_res_timer = $watch.HighRes
    }
    return $r
}

function Median($xs) {
    $v = @($xs | Where-Object { $null -ne $_ } | Sort-Object)
    if ($v.Count -eq 0) { return $null }
    return $v[[int][Math]::Floor($v.Count / 2)]
}

$cases = [ordered]@{
    a = "Design, nothing selected"
    b = "Design, zone selected"
    c = "Content mode"
    d = "Plain strip scrolling"
}
$cpuRuns    = @{ a = @(); b = @(); c = @(); d = @() }
$timingRuns = @{ a = @(); b = @(); c = @(); d = @() }

# The editor cases a, b, c in one process.
function Run-Editor([string]$mode, [int]$run) {
    Reset-Data
    $trace = Join-Path $work "editor_${mode}_run$run.txt"
    $g = Start-Glazeline $trace $mode $true
    $res = @{}
    try {
        Park-Mouse $g.Hwnd
        Start-Sleep -Seconds $SettleSec
        $res.a = Measure-Window $g $trace $mode

        Click-At -Hwnd $g.Hwnd -X $zone.X -Y $zone.Y
        Park-Mouse $g.Hwnd
        Start-Sleep -Seconds $SettleSec
        $res.b = Measure-Window $g $trace $mode

        Click-At -Hwnd $g.Hwnd -X $content.X -Y $content.Y
        Park-Mouse $g.Hwnd
        Start-Sleep -Seconds $SettleSec
        $res.c = Measure-Window $g $trace $mode
        if ($run -eq 1) { Capture-Window -Hwnd $g.Hwnd -OutPath (Join-Path $work "${mode}_c_content.png") | Out-Null }
    }
    finally { Stop-Glazeline $g }
    return $res
}

function Run-Strip([string]$mode, [int]$run) {
    Reset-Data
    $trace = Join-Path $work "strip_${mode}_run$run.txt"
    $g = Start-Glazeline $trace $mode $false
    try {
        Park-Mouse $g.Hwnd
        Start-Sleep -Seconds $SettleSec
        $r = Measure-Window $g $trace $mode
        if ($run -eq 1) { Capture-Window -Hwnd $g.Hwnd -OutPath (Join-Path $work "${mode}_d_strip.png") | Out-Null }
        $rc = New-Object SmokeP+RECT
        [SmokeP]::GetWindowRect($g.Hwnd, [ref]$rc) | Out-Null
        $script:stripSize = "{0}x{1}" -f ($rc.Right - $rc.Left), ($rc.Bottom - $rc.Top)
    }
    finally { Stop-Glazeline $g }
    return $r
}

$started = Get-Date
$saved = $env:GLAZELINE_DATA_DIR
$stripSize = $null
try {
    # Positions pass, trace on: where the zone and the Content mode word are.
    Reset-Data
    $posTrace = Join-Path $work "positions_trace.txt"
    $g = Start-Glazeline $posTrace "trace" $true
    try {
        $zone = Get-ZonePoint -TracePath $posTrace -Zone "headlines"
        Click-At -Hwnd $g.Hwnd -X $zone.X -Y $zone.Y
        Start-Sleep -Milliseconds 600
        $t = Select-String -Path $posTrace -Pattern '\[editor\] mode-rect label="Content" chosen=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)' | Select-Object -Last 1
        if (-not $t) { throw "no mode-rect for Content" }
        $mg = $t.Matches[0].Groups
        $content = @{ X = [int]$mg[1].Value + [int]([int]$mg[3].Value / 2); Y = [int]$mg[2].Value + [int]([int]$mg[4].Value / 2) }
    }
    finally { Stop-Glazeline $g }
    Write-Host ("positions: zone {0},{1}  content word {2},{3}" -f $zone.X, $zone.Y, $content.X, $content.Y)

    for ($run = 1; $run -le $Runs; ++$run) {
        foreach ($mode in "cpu", "timing") {
            $res = Run-Editor $mode $run
            $res.d = Run-Strip $mode $run
            foreach ($k in $cases.Keys) {
                if ($mode -eq "cpu") { $cpuRuns[$k] += $res[$k] } else { $timingRuns[$k] += $res[$k] }
                $x = $res[$k]
                $extra = if ($mode -eq "timing") { " fps {0:N1} p99 {1:N1} ms max {2:N1} ms" -f $x.fps, $x.iv_p99, $x.iv_max } else { "" }
                Write-Host ("run {0} {1,-6} {2}: cpu {3:N1}%  other {4:N1}%{5}" -f $run, $mode, $k, $x.cpu, $x.other, $extra)
            }
        }
    }
}
finally {
    $env:GLAZELINE_DATA_DIR = $saved
    Remove-Item $data -Recurse -Force -ErrorAction SilentlyContinue
}

function F($v, [string]$fmt = "N1") { if ($null -eq $v) { "n/a" } else { ("{0:$fmt}" -f $v) } }

$summary = [ordered]@{}
foreach ($k in $cases.Keys) {
    $c = $cpuRuns[$k]; $t = $timingRuns[$k]
    $summary[$k] = [ordered]@{
        case        = $cases[$k]
        cpu_runs    = @($c | ForEach-Object { [Math]::Round($_.cpu, 2) })
        cpu         = Median ($c | ForEach-Object { $_.cpu })
        other       = Median ($c | ForEach-Object { $_.other })
        fps         = Median ($c | ForEach-Object { $_.fps_stats })
        gpu3d       = Median ($c | ForEach-Object { $_.gpu3d })
        iv_mean     = Median ($t | ForEach-Object { $_.iv_mean })
        iv_p50      = Median ($t | ForEach-Object { $_.iv_p50 })
        iv_p95      = Median ($t | ForEach-Object { $_.iv_p95 })
        iv_p99      = Median ($t | ForEach-Object { $_.iv_p99 })
        iv_max      = Median ($t | ForEach-Object { $_.iv_max })
        iv_max_worst = ($t | ForEach-Object { $_.iv_max } | Measure-Object -Maximum).Maximum
        over20      = Median ($t | ForEach-Object { $_.over20 })
        over33      = Median ($t | ForEach-Object { $_.over33 })
        fps_timing  = Median ($t | ForEach-Object { $_.fps })
        render_p50  = Median ($t | ForEach-Object { $_.render_p50 })
        render_p99  = Median ($t | ForEach-Object { $_.render_p99 })
        cpu_timing  = Median ($t | ForEach-Object { $_.cpu })
    }
}

$report = @(
    "label: $Label",
    "exe: $Exe",
    "assets: $Assets",
    ("date: {0:yyyy-MM-dd HH:mm}  runs: {1}  window: {2} s  settle: {3} s  cores: {4}  plain strip window: {5}" -f $started, $Runs, $Seconds, $SettleSec, $cores, $stripSize),
    "medians of $Runs runs; CPU in % of one core; frame interval in ms; >20/>33 = frames over 20/33 ms in the window",
    "",
    ("{0,-25} {1,-17} {2,6} {3,6} {4,6} {5,7} {6,7} {7,7} {8,7} {9,7} {10,5} {11,5} {12,6}" -f
        "case", "cpu runs", "cpu", "other", "fps", "mean", "p50", "p95", "p99", "max", ">20", ">33", "gpu3D")
)
foreach ($k in $cases.Keys) {
    $s = $summary[$k]
    $report += ("{0,-25} {1,-17} {2,6} {3,6} {4,6} {5,7} {6,7} {7,7} {8,7} {9,7} {10,5} {11,5} {12,6}" -f
        $s.case, (($s.cpu_runs | ForEach-Object { "{0:N1}" -f $_ }) -join " "), (F $s.cpu), (F $s.other), (F $s.fps),
        (F $s.iv_mean), (F $s.iv_p50), (F $s.iv_p95), (F $s.iv_p99), (F $s.iv_max), (F $s.over20 "N0"), (F $s.over33 "N0"),
        (F $s.gpu3d))
}
$report | ForEach-Object { Write-Output $_ }
$report | Set-Content (Join-Path $Out "$Label.txt") -Encoding UTF8

[ordered]@{
    label = $Label; exe = $Exe; assets = $Assets; date = $started.ToString("s"); runs = $Runs
    window_s = $Seconds; settle_s = $SettleSec; cores = $cores; strip_window = $stripSize
    summary = $summary; cpu_pass = $cpuRuns; timing_pass = $timingRuns
} | ConvertTo-Json -Depth 6 | Set-Content (Join-Path $Out "$Label.json") -Encoding UTF8

$summary.Keys | ForEach-Object {
    $s = $summary[$_]
    [pscustomobject]@{
        label = $Label; key = $_; case = $s.case; cpu = $s.cpu; cpu_runs = ($s.cpu_runs -join " "); other = $s.other
        fps = $s.fps; iv_mean = $s.iv_mean; iv_p50 = $s.iv_p50; iv_p95 = $s.iv_p95; iv_p99 = $s.iv_p99; iv_max = $s.iv_max
        over20 = $s.over20; over33 = $s.over33; gpu3d = $s.gpu3d; render_p50 = $s.render_p50; render_p99 = $s.render_p99
        cpu_timing = $s.cpu_timing
    }
} | Export-Csv (Join-Path $Out "$Label.csv") -Encoding UTF8
exit 0
