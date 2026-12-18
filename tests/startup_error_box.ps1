# ──────────────────────────────────────────────────────────────────────
# When start-up fails, the error box is topmost and names the step that failed. The test sends no
# input to the desktop and never takes the foreground.
#
# Starts the strip five times on a temporary copy of tests/fixtures/data, each time breaking
# one of the five start-up steps:
#   graphics    — GLAZELINE_TEST_FAIL_INIT=graphics (the Direct2D factory; no data breaks it)
#   target      — GLAZELINE_TEST_FAIL_INIT=target   (drawing in the window; no data breaks it)
#   text        — GLAZELINE_TEST_FAIL_INIT=text     (the DirectWrite factory; no data breaks it)
#   fonts       — the layout's brand font size set to 0
#   background  — the layout's height and runtime_window.height in config.json set to 0
# For each run:
#   a — an error box shows within BOX_TIMEOUT_MS
#   b — its text starts "Glazeline could not start." and names the step in plain words
#   c — it has the topmost style
#   d — the trace log has the same text on one "startup failed:" line
#   e — closing the box (as OK) ends the process with a nonzero exit code within EXIT_WAIT_MS
# Kills only the processes it started, by id. Never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "startup_error_box"
$runDir = Join-Path $PSScriptRoot "_runs\$scenarioName"
New-Item -ItemType Directory -Force $runDir | Out-Null
$results = @()

$BOX_TIMEOUT_MS = 10000
$EXIT_WAIT_MS   = 5000
$LAYOUT_NAME    = "Shipped Ticker"
$WS_EX_TOPMOST  = 0x8
$GWL_EXSTYLE    = -20
$WM_CLOSE       = 0x0010   # an OK-only box takes it as OK
$MSG_STATIC_ID  = 0xFFFF   # the message box's text control

Add-Type @'
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class ErrBoxW {
    [DllImport("user32.dll", CharSet=CharSet.Unicode)]
    static extern IntPtr FindWindowExW(IntPtr parent, IntPtr after, string cls, string title);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)]
    static extern int GetDlgItemTextW(IntPtr h, int id, StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern int GetWindowLongW(IntPtr h, int i);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
    // The process's dialog window (a message box is class #32770).
    public static IntPtr Box(uint pid) {
        IntPtr h = IntPtr.Zero;
        while ((h = FindWindowExW(IntPtr.Zero, h, "#32770", null)) != IntPtr.Zero) {
            uint p; GetWindowThreadProcessId(h, out p);
            if (p == pid) return h;
        }
        return IntPtr.Zero;
    }
    public static string Text(IntPtr box, int id) {
        var sb = new StringBuilder(4096);
        GetDlgItemTextW(box, id, sb, sb.Capacity);
        return sb.ToString();
    }
}
'@

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
$fixtureProfile = Get-Content (Join-Path $PSScriptRoot "fixtures\data\profiles\shipped-ticker.json") -Raw
$fixtureConfig  = Get-Content (Join-Path $PSScriptRoot "fixtures\data\config.json") -Raw
$brandSizePattern  = '("brand"\s*:\s*\{\s*"size"\s*:\s*)\d+'
$layoutHPattern    = '("container_height"\s*:\s*)\d+'
$runtimeHPattern   = '("runtime_window"\s*:\s*\{[^}]*"height"\s*:\s*)\d+'
foreach ($p in @(@($fixtureProfile, $brandSizePattern), @($fixtureProfile, $layoutHPattern), @($fixtureConfig, $runtimeHPattern))) {
    if ($p[0] -notmatch $p[1]) { Write-Output "INFRA: fixture lacks $($p[1])"; exit 2 }
}

# One start-up. $fail sets GLAZELINE_TEST_FAIL_INIT; $profileText / $configText replace the
# fixture files. $expect is a phrase the box must contain.
function Run-Case([string]$label, [string]$fail, [string]$profileText, [string]$configText, [string]$expect) {
    if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
    Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
    Set-Content (Join-Path $tmp "profiles\shipped-ticker.json") $profileText -NoNewline
    Set-Content (Join-Path $tmp "config.json") $configText -NoNewline
    Set-Content (Join-Path $tmp "settings.json") ('{"profile":"' + $LAYOUT_NAME + '"}') -NoNewline
    $trace = Join-Path $runDir "$label.log"
    if (Test-Path $trace) { Remove-Item $trace -Force }
    $env:GLAZELINE_TRACE_LOG = $trace
    if ($fail) { $env:GLAZELINE_TEST_FAIL_INIT = $fail } else { Remove-Item env:GLAZELINE_TEST_FAIL_INIT -ErrorAction SilentlyContinue }

    $exe  = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
    $proc = Start-Process -FilePath $exe -PassThru
    $out = @()
    try {
        $script:box = [IntPtr]::Zero
        $shown = Wait-Until -TimeoutMs $BOX_TIMEOUT_MS -What "$label error box" -NoThrow {
            $script:box = [ErrBoxW]::Box([uint32]$proc.Id)
            ($script:box -ne [IntPtr]::Zero) -or $proc.HasExited
        }
        $box = $script:box
        $out += Report ($box -ne [IntPtr]::Zero) "${label} a: an error box shows"
        if ($box -eq [IntPtr]::Zero) { return $out }

        $text = [ErrBoxW]::Text($box, $MSG_STATIC_ID)
        $oneLine = ($text -replace '\n+', ' ')
        Write-Host "      box: $oneLine"
        $out += Report ($text.StartsWith("Glazeline could not start.") -and $text.Contains($expect)) `
            "${label} b: the box says Glazeline could not start and names the step ('$expect')"

        $topmost = ([ErrBoxW]::GetWindowLongW($box, $GWL_EXSTYLE) -band $WS_EX_TOPMOST) -ne 0
        $out += Report $topmost "${label} c: the box has the topmost style"

        $logged = (Test-Path $trace) -and (Select-String -Path $trace -SimpleMatch -Quiet -Pattern ("startup failed: " + $oneLine))
        $out += Report $logged "${label} d: the trace log has the box's text"

        [ErrBoxW]::PostMessageW($box, $WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null
        $ended = Wait-Until { $proc.HasExited } -TimeoutMs $EXIT_WAIT_MS -What "$label to exit" -NoThrow
        $out += Report ($ended -and $proc.ExitCode -ne 0) "${label} e: closing the box ends the process with a nonzero code ($(if ($ended) { $proc.ExitCode } else { 'still running' }))"
        return $out
    }
    finally {
        if (-not $proc.HasExited) {
            Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
            Wait-Until { $proc.HasExited } -TimeoutMs $EXIT_WAIT_MS -What "the strip to exit" -NoThrow | Out-Null
        }
    }
}

$savedDataDir = $env:GLAZELINE_DATA_DIR
try {
    $env:GLAZELINE_DATA_DIR    = $tmp
    $env:GLAZELINE_COLORS_PATH = (Resolve-Path (Join-Path $PSScriptRoot "..\assets\colors.json")).Path
    Remove-Item env:GLAZELINE_EDITOR_MODE -ErrorAction SilentlyContinue

    $noFont   = $fixtureProfile -replace $brandSizePattern, '${1}0'
    $noHeight = $fixtureProfile -replace $layoutHPattern, '${1}0'
    $noRtH    = $fixtureConfig  -replace $runtimeHPattern, '${1}0'

    $results += Run-Case "graphics"   "graphics" $fixtureProfile $fixtureConfig "could not set up Windows graphics"
    $results += Run-Case "target"     "target"   $fixtureProfile $fixtureConfig "could not set up drawing in its window"
    $results += Run-Case "text"       "text"     $fixtureProfile $fixtureConfig "could not set up Windows text drawing"
    $results += Run-Case "fonts"      ""         $noFont         $fixtureConfig "could not load the fonts for the layout `"$LAYOUT_NAME`""
    $results += Run-Case "background" ""         $noHeight       $noRtH         "the layout `"$LAYOUT_NAME`" has no height"
}
finally {
    Remove-Item env:GLAZELINE_COLORS_PATH    -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_TEST_FAIL_INIT -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_TRACE_LOG      -ErrorAction SilentlyContinue
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
