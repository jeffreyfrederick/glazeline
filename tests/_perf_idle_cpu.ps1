# Editor CPU at rest. Not a suite scenario (leading underscore): run it by hand, through the
# GUI lock, before and after a change to the frame loop.
#
#   pwsh -NoProfile -File tests\_perf_idle_cpu.ps1 [-Exe <glazeline.exe>] [-Runs 3]
#
# Shipped Ticker layout, 1920x1000 window, strip fitted, Overlay off, on a temporary copy of
# assets (never assets itself). Three scenarios, each measured after a settle with the mouse
# off the window:
#   a  Design, nothing selected
#   b  Design, the headlines zone selected
#   c  Content mode on headlines
# CPU is the process's TotalProcessorTime delta over the window, as a percent of one core.
# Frames per second come from GLAZELINE_FRAME_STATS; GPU (3D engine) from the GPU Engine
# performance counters when Windows has them. Each run is a fresh process; the table shows
# every run and the median.
param(
    [string]$Exe,
    [int]$Runs = 3,
    [int]$SettleSec = 5,
    [int]$Seconds = 30,
    [string]$Profile = "Ticker",
    [string]$Out
)
$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
. (Join-Path $here "_helpers.ps1")
if (-not $Exe) { $Exe = (Resolve-Path (Join-Path $here "..\build\glazeline.exe")).Path }
if (-not $Out) { $Out = Join-Path $here "_runs\perf_idle_cpu" }
New-Item -ItemType Directory -Force $Out | Out-Null

Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class PerfP {
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
}
'@ -ErrorAction SilentlyContinue
Add-Type -AssemblyName System.Windows.Forms -ErrorAction SilentlyContinue

$WindowW = 1920; $WindowH = 1000
$WM_MOUSELEAVE = 0x02A3
$repo = (Resolve-Path (Join-Path $here "..")).Path
$data = Join-Path ([IO.Path]::GetTempPath()) ("glazeline_perf_" + $PID)

function Reset-Data {
    if (Test-Path $data) { Remove-Item $data -Recurse -Force }
    Copy-Item (Join-Path $repo "assets") $data -Recurse
    Set-Content -Path (Join-Path $data "settings.json") -Value "{`"profile`":`"$Profile`"}" -Encoding UTF8 -NoNewline
    $env:GLAZELINE_DATA_DIR = $data
}

# The pointer goes to the screen's left edge, outside the window (which sits 80 px in), and
# the window is told the mouse left it, so no hover state stays behind.
function Park-Mouse([IntPtr]$hwnd) {
    $wa = [System.Windows.Forms.Screen]::PrimaryScreen.WorkingArea
    [PerfP]::SetCursorPos($wa.X, $wa.Y + $wa.Height - 1) | Out-Null
    [SmokeP]::PostMessageW($hwnd, $WM_MOUSELEAVE, [IntPtr]0, [IntPtr]0) | Out-Null
}

function Start-Glazeline([string]$tracePath, [bool]$trace) {
    $env:GLAZELINE_EDITOR_MODE = "1"
    Remove-Item env:GLAZELINE_DEBUG_OVERLAY, env:GLAZELINE_TEST_NO_AUTOFIT, env:GLAZELINE_DEVELOPER_VIEW -ErrorAction SilentlyContinue
    if ($trace) { $env:GLAZELINE_INSPECTOR_TRACE = "1"; Remove-Item env:GLAZELINE_FRAME_STATS -ErrorAction SilentlyContinue }
    else        { Remove-Item env:GLAZELINE_INSPECTOR_TRACE -ErrorAction SilentlyContinue; $env:GLAZELINE_FRAME_STATS = "1" }
    if (Test-Path $tracePath) { Remove-Item $tracePath -Force }
    $env:GLAZELINE_TRACE_LOG = $tracePath
    $proc = Start-Process -FilePath $Exe -PassThru
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 80; ++$i) {
        Start-Sleep -Milliseconds 100
        $hwnd = [SmokeP]::FindWindowW("GlazelineTicker", [NullString]::Value)
        if ($hwnd -ne [IntPtr]::Zero) { break }
    }
    if ($hwnd -eq [IntPtr]::Zero) { Stop-Process -Id $proc.Id -Force; throw "window did not appear" }
    $wa = [System.Windows.Forms.Screen]::PrimaryScreen.WorkingArea
    [SmokeP]::MoveWindow($hwnd, $wa.X + 80, $wa.Y + 80, $WindowW, $WindowH, $true) | Out-Null
    Request-Foreground -Hwnd $hwnd
    Start-Sleep -Milliseconds 1500
    return @{ Proc = $proc; Hwnd = $hwnd }
}

function Stop-Glazeline($g) {
    if ($g -and $g.Proc -and -not $g.Proc.HasExited) { Stop-Process -Id $g.Proc.Id -Force -ErrorAction SilentlyContinue }
    Start-Sleep -Milliseconds 300
    foreach ($v in "GLAZELINE_EDITOR_MODE", "GLAZELINE_INSPECTOR_TRACE", "GLAZELINE_TRACE_LOG", "GLAZELINE_FRAME_STATS") {
        Remove-Item "env:$v" -ErrorAction SilentlyContinue
    }
}

# 3D engine utilization of one process, summed over its engines, sampled every 5 s across the
# window. Returns $null when the counters are not there.
function Measure-Window($g, [string]$tracePath) {
    $p = Get-Process -Id $g.Proc.Id
    $linesBefore = @(Get-Content $tracePath -ErrorAction SilentlyContinue).Count
    $t0 = $p.TotalProcessorTime
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $gpu = $null
    try {
        $path = "\GPU Engine(pid_$($g.Proc.Id)_*engtype_3D)\Utilization Percentage"
        $samples = Get-Counter -Counter $path -SampleInterval 5 -MaxSamples ([int]($Seconds / 5)) -ErrorAction Stop
        $sums = foreach ($s in $samples) { ($s.CounterSamples | Measure-Object -Property CookedValue -Sum).Sum }
        $gpu = ($sums | Measure-Object -Average).Average
    } catch { $gpu = $null }
    $left = $Seconds * 1000 - $sw.ElapsedMilliseconds
    if ($left -gt 0) { Start-Sleep -Milliseconds $left }
    $p.Refresh()
    $cpu = ($p.TotalProcessorTime - $t0).TotalMilliseconds / $sw.Elapsed.TotalMilliseconds * 100
    $fps = $null
    $lines = @(Get-Content $tracePath -ErrorAction SilentlyContinue)
    $ns = @()
    for ($i = $linesBefore; $i -lt $lines.Count; ++$i) {
        if ($lines[$i] -match 'frames n=(\d+)') { $ns += [int]$Matches[1] }
    }
    if ($ns.Count -gt 0) { $fps = ($ns | Measure-Object -Average).Average }
    return @{ Cpu = $cpu; Fps = $fps; Gpu = $gpu }
}

function Median($xs) {
    $v = @($xs | Where-Object { $null -ne $_ } | Sort-Object)
    if ($v.Count -eq 0) { return $null }
    return $v[[int][Math]::Floor($v.Count / 2)]
}

$saved = $env:GLAZELINE_DATA_DIR
$results = @{ a = @(); b = @(); c = @() }
try {
    # Pass 1, trace on: where the zone and the Content mode word are.
    Reset-Data
    $posTrace = Join-Path $Out "positions_trace.txt"
    $g = Start-Glazeline $posTrace $true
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
        Reset-Data
        $frames = Join-Path $Out "frames_run$run.txt"
        $g = Start-Glazeline $frames $false
        try {
            Park-Mouse $g.Hwnd
            Start-Sleep -Seconds $SettleSec
            $results.a += Measure-Window $g $frames

            Click-At -Hwnd $g.Hwnd -X $zone.X -Y $zone.Y
            Park-Mouse $g.Hwnd
            Start-Sleep -Seconds $SettleSec
            $results.b += Measure-Window $g $frames
            Capture-Window -Hwnd $g.Hwnd -OutPath (Join-Path $Out "run${run}_b_selected.png") | Out-Null

            Click-At -Hwnd $g.Hwnd -X $content.X -Y $content.Y
            Park-Mouse $g.Hwnd
            Start-Sleep -Seconds $SettleSec
            $results.c += Measure-Window $g $frames
            Capture-Window -Hwnd $g.Hwnd -OutPath (Join-Path $Out "run${run}_c_content.png") | Out-Null
        }
        finally { Stop-Glazeline $g }
        Write-Host ("run {0}: a {1:N1}%  b {2:N1}%  c {3:N1}%" -f $run, $results.a[-1].Cpu, $results.b[-1].Cpu, $results.c[-1].Cpu)
    }
}
finally {
    $env:GLAZELINE_DATA_DIR = $saved
    Remove-Item $data -Recurse -Force -ErrorAction SilentlyContinue
}

$names = @{ a = "Design, nothing selected"; b = "Design, zone selected"; c = "Content mode" }
$report = @("exe: $Exe", ("{0,-26} {1,-24} {2,8} {3,8} {4,8}" -f "scenario", "cpu runs (% of a core)", "median", "fps", "gpu 3D%"))
foreach ($k in "a", "b", "c") {
    $runsTxt = ($results[$k] | ForEach-Object { "{0:N1}" -f $_.Cpu }) -join " "
    $fps = Median ($results[$k] | ForEach-Object { $_.Fps })
    $gpu = Median ($results[$k] | ForEach-Object { $_.Gpu })
    $report += ("{0,-26} {1,-24} {2,8:N1} {3,8} {4,8}" -f $names[$k], $runsTxt, (Median ($results[$k] | ForEach-Object { $_.Cpu })),
                $(if ($null -ne $fps) { "{0:N1}" -f $fps } else { "n/a" }), $(if ($null -ne $gpu) { "{0:N1}" -f $gpu } else { "n/a" }))
}
$report | ForEach-Object { Write-Output $_ }
$report | Set-Content (Join-Path $Out "cpu.txt")
exit 0
