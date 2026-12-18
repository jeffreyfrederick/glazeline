# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE -- Inspector scenario helper library.
#
# Dot-source from each scenario script:. $PSScriptRoot/_helpers.ps1
#
# Surface:
#   Boot-Editor      $ProfileName $TracePath [-WindowW N -WindowH N]
#                    Launches glazeline.exe in editor mode with
#                    GLAZELINE_INSPECTOR_TRACE enabled and the named
#                    profile pre-seeded into settings.json. Returns a
#                    context hashtable used by all other helpers.
#   Stop-Editor      $Ctx
#                    Kills the process, restores settings.json, clears
#                    env vars. Idempotent. Call from a finally block.
#   Get-FieldRect    $TracePath $FieldId
#                    Parses INSPECTOR_TRACE for the LATEST field-rect
#                    line matching the field id. Returns
#                    @{ X; Y; W; H } in client coords, or $null.
#   Click-At         $Hwnd $X $Y
#                    PostMessage WM_LBUTTONDOWN + WM_LBUTTONUP at the
#                    given client coords. Used for canvas selection.
#   Click-Field      $Hwnd $Rect
#                    Click at the center of a field rect (returned by
#                    Get-FieldRect).
#   Press-Key        $Hwnd $Vk
#                    PostMessage WM_KEYDOWN + WM_KEYUP for a virtual
#                    key. VK_RETURN / VK_ESCAPE / VK_TAB etc. exposed
#                    as $script-level globals below.
#   Type-Text        $Hwnd $Text
#                    Per-char WM_CHAR posts. For typing into a focused
#                    inspector field.
#   Capture-Window   $Hwnd $OutPath
#                    Full outer-window PNG to $OutPath (title bar +
#                    borders + client area). Auto-creates parent dir.
#                    For human review of visual changes.
#   Capture-Rect     $Hwnd $Rect $OutPath
#                    PNG of a client-coord region (the @{X;Y;W;H} shape
#                    Get-FieldRect / Get-HeaderRect return); translates
#                    via ClientToScreen so the crop matches the rect the
#                    inspector trace named.
#   Get-StripLayout  $TracePath
#                    The newest zone-rect / zone-drawn block plus the brand
#                    and clock chrome-rects and the zoom (see its comment).
#   Expect-Trace     $TracePath $Pattern [$VName]
#   Refute-Trace     $TracePath $Pattern [$VName]
#                    Assertion helpers. Both print a labeled PASS/FAIL
#                    line and return $true/$false so the scenario can
#                    collect results and emit a summary.
#   Sync-Editor      $Hwnd                 wait until the editor has handled
#                    everything posted so far and its rects are still
#   Wait-Trace       $TracePath $Pattern [-Since N]   wait for a trace line
#   Wait-Until       { condition }          wait for anything else
#                    (see "Waiting on the app instead of sleeping")
# ──────────────────────────────────────────────────────────────────────

# P/Invoke surface for synthetic Win32 input + screen-region capture.
# Single class so every helper that needs Win32 reaches into the same
# place — eliminates the per-script "declare WP / WP2 / WP3" collision
# foot-gun that one-shot capture verifiers used to hit when re-run in
# the same pwsh session.

# Every test reads and writes its own copy of the data, never assets/.
$env:GLAZELINE_DATA_DIR = Join-Path $PSScriptRoot "fixtures\data"

Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class SmokeP {
    [DllImport("user32.dll", CharSet=CharSet.Unicode)]
    public static extern IntPtr FindWindowW(string lpClassName, string lpWindowName);
    [DllImport("user32.dll")]
    public static extern bool   PostMessageW(IntPtr h, uint Msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")]
    public static extern IntPtr SendMessageW(IntPtr h, uint Msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")]
    public static extern bool   MoveWindow(IntPtr h, int X, int Y, int W, int H, bool R);
    [DllImport("user32.dll")]
    public static extern IntPtr SetForegroundWindow(IntPtr h);

    // Capture-primitive plumbing. GetWindowRect for full-window snapshots;
    // ClientToScreen translates a client-coord trace rect (Get-FieldRect /
    // Get-HeaderRect output) into the screen coords CopyFromScreen needs.
    [DllImport("user32.dll")]
    public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")]
    public static extern bool ClientToScreen(IntPtr h, ref POINT p);

    // SendInput: real keyboard input, for the Alt tap in Request-Foreground. It goes to the
    // foreground window, not to a chosen HWND.
    [DllImport("user32.dll")]
    public static extern uint SendInput(uint nInputs, INPUT[] pInputs, int cbSize);
    [DllImport("user32.dll")]
    public static extern IntPtr GetForegroundWindow();

    [StructLayout(LayoutKind.Sequential)]
    public struct RECT  { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)]
    public struct POINT { public int X, Y; }

    // INPUT struct + KEYBDINPUT union member for SendInput. We only need
    // the keyboard path; the union is laid out explicitly so the struct
    // size matches sizeof(INPUT) on x64 (40 bytes — 4 type + 4 pad + 32
    // union). The mouse/hardware paths are not used here.
    [StructLayout(LayoutKind.Sequential)]
    public struct KEYBDINPUT {
        public ushort wVk;
        public ushort wScan;
        public uint   dwFlags;     // KEYEVENTF_KEYUP = 0x0002
        public uint   time;
        public IntPtr dwExtraInfo;
        // Pad union to 32 bytes (MOUSEINPUT's size, the largest member).
        public uint   _pad0;
        public uint   _pad1;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct INPUT {
        public uint        type;   // INPUT_KEYBOARD = 1
        public KEYBDINPUT  ki;
    }

    public const uint INPUT_KEYBOARD   = 1;
    public const uint KEYEVENTF_KEYUP  = 0x0002;

    // Send a single key event (down or up). Caller-side modifier-sequence
    // owner; this is the lowest-level helper. SendInput returns the number
    // of events successfully injected; caller may check but most uses
    // just trust it (failures here would indicate session lock / desktop
    // switch — fatal for the test regardless).
    public static uint SendKeyEvent(ushort vk, bool keyUp) {
        INPUT[] inputs = new INPUT[1];
        inputs[0].type = INPUT_KEYBOARD;
        inputs[0].ki.wVk = vk;
        inputs[0].ki.wScan = 0;
        inputs[0].ki.dwFlags = keyUp ? KEYEVENTF_KEYUP : 0u;
        inputs[0].ki.time = 0;
        inputs[0].ki.dwExtraInfo = IntPtr.Zero;
        return SendInput(1, inputs, Marshal.SizeOf(typeof(INPUT)));
    }
}
'@ -ErrorAction SilentlyContinue

# The top-level window of a class that belongs to one process (FindWindow alone returns
# whichever window of that class it meets first).
Add-Type -ErrorAction SilentlyContinue @'
using System;
using System.Runtime.InteropServices;
public static class SmokeWin {
    [DllImport("user32.dll", CharSet=CharSet.Unicode)]
    static extern IntPtr FindWindowExW(IntPtr parent, IntPtr after, string cls, string title);
    [DllImport("user32.dll")]
    static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    public static IntPtr FindForProcess(string cls, uint pid) {
        IntPtr h = IntPtr.Zero;
        while ((h = FindWindowExW(IntPtr.Zero, h, cls, null)) != IntPtr.Zero) {
            uint p; GetWindowThreadProcessId(h, out p);
            if (p == pid) return h;
        }
        return IntPtr.Zero;
    }
}
'@

# System.Drawing for Bitmap + Graphics.CopyFromScreen. Loaded once at
# helper-import time so capture helpers don't pay a per-call Add-Type.
Add-Type -AssemblyName System.Drawing -ErrorAction SilentlyContinue

# Win32 message + virtual-key constants. Script-scoped so scenarios
# dot-sourcing this file see them as $VK_RETURN etc.
$script:WM_LBUTTONDOWN = 0x0201
$script:WM_LBUTTONUP   = 0x0202
$script:WM_MOUSEMOVE   = 0x0200
$script:WM_KEYDOWN     = 0x0100
$script:WM_KEYUP       = 0x0101
$script:WM_CHAR        = 0x0102
$script:MK_LBUTTON     = 0x0001
# PART 1b — WM_APP test-command hook messages. Posted to main HWND;
# main.cpp's WndProc dispatches when GLAZELINE_INSPECTOR_TRACE=1.
$script:WM_APP            = 0x8000
$script:WM_APP_TEST_UNDO  = 0x8001   # WM_APP + 1
$script:WM_APP_TEST_REDO  = 0x8002   # WM_APP + 2
$script:VK_RETURN      = 0x0D
$script:VK_ESCAPE      = 0x1B
$script:VK_TAB         = 0x09
$script:VK_LEFT        = 0x25
$script:VK_UP          = 0x26
$script:VK_RIGHT       = 0x27
$script:VK_DOWN        = 0x28
$script:VK_BACK        = 0x08
$script:VK_DELETE      = 0x2E
$script:VK_HOME        = 0x24
$script:VK_END         = 0x23
# Modifier keys. PostMessage can't make them count as held (GetKeyState).
$script:VK_SHIFT       = 0x10
$script:VK_CONTROL     = 0x11

# Globalize for scenarios that dot-source.
$Global:WM_LBUTTONDOWN = $script:WM_LBUTTONDOWN
$Global:WM_LBUTTONUP   = $script:WM_LBUTTONUP
$Global:WM_MOUSEMOVE   = $script:WM_MOUSEMOVE
$Global:WM_KEYDOWN     = $script:WM_KEYDOWN
$Global:WM_KEYUP       = $script:WM_KEYUP
$Global:WM_CHAR        = $script:WM_CHAR
$Global:MK_LBUTTON     = $script:MK_LBUTTON
$Global:VK_RETURN      = $script:VK_RETURN
$Global:VK_ESCAPE      = $script:VK_ESCAPE
$Global:VK_TAB         = $script:VK_TAB
$Global:VK_LEFT        = $script:VK_LEFT
$Global:VK_UP          = $script:VK_UP
$Global:VK_RIGHT       = $script:VK_RIGHT
$Global:VK_DOWN        = $script:VK_DOWN
$Global:VK_BACK        = $script:VK_BACK
$Global:VK_DELETE      = $script:VK_DELETE
$Global:VK_HOME        = $script:VK_HOME
$Global:VK_END         = $script:VK_END
$Global:VK_SHIFT       = $script:VK_SHIFT
$Global:VK_CONTROL     = $script:VK_CONTROL

# ─── Waiting on the app instead of sleeping ───────────────────────────
# Tests wait for the line the app writes when something has happened, not for a fixed time.
#   Get-TraceMark  $TracePath            the trace's length now; pass it as -Since so a wait
#                                         only sees lines written after this point
#   Wait-Trace     $TracePath $Pattern [-Since N] [-TimeoutMs N] [-Count N] [-NoThrow]
#                  polls the trace for a line matching $Pattern (written after -Since) and
#                  returns the newest match's $Matches. On timeout it prints a WAIT TIMEOUT line
#                  and throws (the test fails), or with -NoThrow returns $null.
#   Sync-Editor    $Hwnd [-TimeoutMs N]
#                  posts the test sync key (F24 key-up, GLAZELINE_INSPECTOR_TRACE only) and
#                  waits for its "[test] sync n=N" answer: every message posted before it is
#                  handled, a whole frame has been drawn since, and the trace has gone quiet
#                  (no rect still moving). Throws on timeout like Wait-Trace.
#   Wait-Until     { condition } [-TimeoutMs N] [-What text] [-NoThrow]
#                  polls a script block until it returns true (files written, pixels shown).
$script:TRACE_POLL_MS = 20   # how often waits look again

function Get-TraceMark {
    param([Parameter(Mandatory=$true)][string]$TracePath)
    if (-not (Test-Path $TracePath)) { return [long]0 }
    return [long]([System.IO.FileInfo]::new($TracePath).Length)
}

# The complete lines written to the trace after byte $Since.
function Read-TraceSince([string]$TracePath, [long]$Since) {
    if (-not (Test-Path $TracePath)) { return @() }
    $fs = [System.IO.File]::Open($TracePath, 'Open', 'Read', 'ReadWrite, Delete')
    try {
        if ($fs.Length -le $Since) { return @() }
        $fs.Seek($Since, 'Begin') | Out-Null
        $buf = New-Object byte[] ($fs.Length - $Since)
        $n = $fs.Read($buf, 0, $buf.Length)
    } finally { $fs.Dispose() }
    $text = [System.Text.Encoding]::UTF8.GetString($buf, 0, $n)
    $end = $text.LastIndexOf("`n")
    if ($end -lt 0) { return @() }
    return $text.Substring(0, $end).Split("`n") | ForEach-Object { $_.TrimEnd("`r") }
}

function Wait-Trace {
    param(
        [Parameter(Mandatory=$true)][string]$TracePath,
        [Parameter(Mandatory=$true)][string]$Pattern,
        [long]$Since = 0,
        [int]$TimeoutMs = 5000,
        [int]$Count = 1,
        [switch]$NoThrow
    )
    $deadline = [DateTime]::UtcNow.AddMilliseconds($TimeoutMs)
    while ($true) {
        $found = 0; $last = $null
        foreach ($line in (Read-TraceSince $TracePath $Since)) {
            if ($line -match $Pattern) { ++$found; $last = $Matches.Clone() }
        }
        if ($found -ge $Count) { return $last }
        if ([DateTime]::UtcNow -ge $deadline) { break }
        Start-Sleep -Milliseconds $script:TRACE_POLL_MS   # poll interval
    }
    $msg = "WAIT TIMEOUT: /$Pattern/ x$Count not in the trace within $TimeoutMs ms ($TracePath)"
    Write-Host "  $msg"
    if ($NoThrow) { return $null }
    throw $msg
}

function Wait-Until {
    param(
        [Parameter(Mandatory=$true)][scriptblock]$Condition,
        [int]$TimeoutMs = 5000,
        [string]$What = "condition",
        [switch]$NoThrow
    )
    $deadline = [DateTime]::UtcNow.AddMilliseconds($TimeoutMs)
    while ($true) {
        if (& $Condition) { return $true }
        if ([DateTime]::UtcNow -ge $deadline) { break }
        Start-Sleep -Milliseconds $script:TRACE_POLL_MS   # poll interval
    }
    $msg = "WAIT TIMEOUT: $What not met within $TimeoutMs ms"
    Write-Host "  $msg"
    if ($NoThrow) { return $false }
    throw $msg
}

# Editors booted by Boot-Editor in this process: window -> @{ Trace; N } for Sync-Editor.
if ($null -eq $Global:GlzSync) { $Global:GlzSync = @{} }
$script:VK_F24 = 0x87

function Sync-Editor {
    param([Parameter(Mandatory=$true)][IntPtr]$Hwnd, [int]$TimeoutMs = 5000)
    $s = $Global:GlzSync[[int64]$Hwnd]
    if ($null -eq $s) { throw "Sync-Editor: no editor booted for this window" }
    $s.N++
    $mark = Get-TraceMark $s.Trace
    # Key-up only: lParam bit 31 (transition) and 30 (was down) set, repeat count 1.
    [SmokeP]::PostMessageW($Hwnd, $script:WM_KEYUP, [IntPtr]$script:VK_F24, [IntPtr]0xC0000001) | Out-Null
    $null = Wait-Trace -TracePath $s.Trace -Pattern ("^\[test\] sync n=" + $s.N + "$") -Since $mark -TimeoutMs $TimeoutMs
}

# After input: Sync-Editor when this process booted the window (Boot-Editor), else the fixed
# pause the helper always had (a window started some other way has no sync bookkeeping).
function Settle-Editor {
    param([IntPtr]$Hwnd, [int]$FallbackMs)
    if ($Global:GlzSync.ContainsKey([int64]$Hwnd)) { Sync-Editor -Hwnd $Hwnd }
    else { Start-Sleep -Milliseconds $FallbackMs }   # no sync for this window: the old pause
}

function MakeLParam([int]$x, [int]$y) {
    return [IntPtr](($y -shl 16) -bor ($x -band 0xFFFF))
}

function Boot-Editor {
    param(
        [Parameter(Mandatory=$true)][string]$ProfileName,
        [Parameter(Mandatory=$true)][string]$TracePath,
        [int]$WindowW = 1920,
        [int]$WindowH = 600,
        # The editor starts with Overlay off and the strip centered and fitted. Older scripts
        # find zones by Overlay's name tabs and click fixed screen positions, so by default
        # the harness turns Overlay on and keeps the old placement (100%, top left).
        # -AutoFit boots with the real placement; -NoOverlay with Overlay off.
        [switch]$AutoFit,
        [switch]$NoOverlay,
        # -DeveloperView boots with Developer view on (ids, flex and pixel math, fps).
        [switch]$DeveloperView,
        # -DataDir reads and writes another copy of the data (GLAZELINE_DATA_DIR) instead of
        # fixtures\data. Never point it at assets.
        [string]$DataDir
    )
    $here = $PSScriptRoot
    $exe  = (Resolve-Path (Join-Path $here "..\build\glazeline.exe")).Path
    $settingsPath = Join-Path $here "fixtures\data\settings.json"
    if ($DataDir) {
        $env:GLAZELINE_DATA_DIR = $DataDir
        $settingsPath = Join-Path $DataDir "settings.json"
    }
    $settingsPath = [System.IO.Path]::GetFullPath($settingsPath)

    # ── Target-monitor resolution (PART 1a, ────────────────
    # GLAZELINE_TEST_MONITOR=N selects display N (1-indexed; matches Windows Settings UI
    # convention). Unset → primary. The target's WorkingArea becomes the anchor for the
    # editor's startup position and is exported in the returned $ctx so scenarios can
    # derive geometry from it (maximize-against-work-area assertions, etc.). Primary-monitor geometry assumptions in
    # scenarios = portability bug; derive from $ctx.WorkArea instead.
    #
    # System.Windows.Forms.Screen.AllScreens is loaded once here so every Boot-Editor
    # invocation can resolve the env without re-loading the assembly. Add-Type's
    # -ErrorAction SilentlyContinue makes the load idempotent across pwsh sessions.
    Add-Type -AssemblyName System.Windows.Forms -ErrorAction SilentlyContinue
    $screens = [System.Windows.Forms.Screen]::AllScreens
    $targetScreen = $null
    $monitorEnv = $env:GLAZELINE_TEST_MONITOR
    if ($monitorEnv -and $monitorEnv -as [int]) {
        $idx = [int]$monitorEnv - 1
        if ($idx -ge 0 -and $idx -lt $screens.Length) {
            $targetScreen = $screens[$idx]
        }
    }
    if ($null -eq $targetScreen) {
        $targetScreen = [System.Windows.Forms.Screen]::PrimaryScreen
    }
    $workArea = @{
        X      = $targetScreen.WorkingArea.X
        Y      = $targetScreen.WorkingArea.Y
        Width  = $targetScreen.WorkingArea.Width
        Height = $targetScreen.WorkingArea.Height
        Primary = $targetScreen.Primary
        Device = $targetScreen.DeviceName
    }

    # Snapshot existing settings.json so the harness can restore it on tear-down.
    # The editor writes to settings.json on close (window position, profile
    # selection) -- without restore, the harness would dirty the dev's saved
    # state on every run.
    $settingsBackup = $null
    if (Test-Path $settingsPath) {
        $settingsBackup = Get-Content -Path $settingsPath -Raw -Encoding UTF8
    }
    Set-Content -Path $settingsPath -Value "{`"profile`":`"$ProfileName`"}" -Encoding UTF8 -NoNewline

    if (Test-Path $TracePath) { Remove-Item $TracePath -Force }
    New-Item -ItemType Directory -Path (Split-Path $TracePath) -Force | Out-Null

    $env:GLAZELINE_EDITOR_MODE     = "1"
    $env:GLAZELINE_INSPECTOR_TRACE = "1"
    $env:GLAZELINE_TRACE_LOG       = $TracePath
    if ($NoOverlay) { Remove-Item env:GLAZELINE_DEBUG_OVERLAY -ErrorAction SilentlyContinue }
    else            { $env:GLAZELINE_DEBUG_OVERLAY = "1" }
    if ($AutoFit) { Remove-Item env:GLAZELINE_TEST_NO_AUTOFIT -ErrorAction SilentlyContinue }
    else          { $env:GLAZELINE_TEST_NO_AUTOFIT = "1" }
    if ($DeveloperView) { $env:GLAZELINE_DEVELOPER_VIEW = "1" }
    else                { Remove-Item env:GLAZELINE_DEVELOPER_VIEW -ErrorAction SilentlyContinue }

    $proc = Start-Process -FilePath $exe -PassThru
    # Poll for the window. Editor boot includes config parse + first
    # compile + first render -- usually well under 1s but be generous on
    # cold runs. Use [NullString]::Value (not $null) for the window-name
    # parameter -- PowerShell marshals $null to "" which makes FindWindow
    # search for windows with empty titles instead of any-title.
    # Only this process's window counts: another glazeline (a different checkout, or one
    # left open) must never be the window a test drives or captures.
    $hwnd = [IntPtr]::Zero
    $deadline = [DateTime]::UtcNow.AddSeconds(8)
    while ([DateTime]::UtcNow -lt $deadline) {
        Start-Sleep -Milliseconds 20   # poll interval
        $hwnd = [SmokeWin]::FindForProcess("GlazelineTicker", [uint32]$proc.Id)
        if ($hwnd -ne [IntPtr]::Zero) { break }
    }
    if ($hwnd -eq [IntPtr]::Zero) {
        Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
        throw "Boot-Editor: glazeline window did not appear within 8s"
    }
    # MoveWindow target = target monitor's WorkingArea origin + 80px
    # inset. Pre-PART-1a this was hardcoded (80, 80) anchored to the
    # primary monitor's origin (0, 0). Now anchored to whichever
    # monitor GLAZELINE_TEST_MONITOR selected.
    $mwX = $workArea.X + 80
    $mwY = $workArea.Y + 80
    [SmokeP]::MoveWindow($hwnd, $mwX, $mwY, $WindowW, $WindowH, $true) | Out-Null
    Request-Foreground -Hwnd $hwnd
    # Settle: post-MoveWindow recompile + at least one render frame so
    # field-rect emits are in the trace before any Get-FieldRect lookup.
    $Global:GlzSync[[int64]$hwnd] = @{ Trace = $TracePath; N = 0 }
    try { Sync-Editor -Hwnd $hwnd -TimeoutMs 10000 }
    catch { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue; throw }

    return @{
        Hwnd           = $hwnd
        Process        = $proc
        TracePath      = $TracePath
        SettingsBackup = $settingsBackup
        SettingsPath   = $settingsPath
        WorkArea       = $workArea
        MainX          = $mwX
        MainY          = $mwY
        MainW          = $WindowW
        MainH          = $WindowH
    }
}

function Stop-Editor {
    param([Parameter(Mandatory=$true)]$Ctx)
    if ($Ctx.Process -and -not $Ctx.Process.HasExited) {
        Stop-Process -Id $Ctx.Process.Id -Force -ErrorAction SilentlyContinue
        $null = $Ctx.Process.WaitForExit(3000)
    }
    if ($Ctx.Hwnd) { $Global:GlzSync.Remove([int64]$Ctx.Hwnd) }
    if ($null -ne $Ctx.SettingsBackup) {
        Set-Content -Path $Ctx.SettingsPath -Value $Ctx.SettingsBackup -Encoding UTF8 -NoNewline
    } elseif (Test-Path $Ctx.SettingsPath) {
        # No backup means settings.json didn't exist pre-run -- remove the
        # harness-seeded one so the dev's slate stays clean.
        Remove-Item $Ctx.SettingsPath -Force -ErrorAction SilentlyContinue
    }
    Remove-Item env:GLAZELINE_EDITOR_MODE     -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_INSPECTOR_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_TRACE_LOG       -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DEBUG_OVERLAY   -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_TEST_NO_AUTOFIT -ErrorAction SilentlyContinue
}

function Get-FieldRect {
    param(
        [Parameter(Mandatory=$true)][string]$TracePath,
        [Parameter(Mandatory=$true)][string]$FieldId,
        [string]$Zone = $null
    )
    if (-not (Test-Path $TracePath)) { return $null }
    $zonePat = if ($Zone) { [regex]::Escape($Zone) } else { '[^"]*' }
    $pattern = "field-rect field=$FieldId profile=\d+ zone=`"$zonePat`" x=(\d+) y=(\d+) w=(\d+) h=(\d+)"
    $latest = $null
    foreach ($line in Get-Content $TracePath) {
        if ($line -match $pattern) {
            $latest = @{
                X = [int]$Matches[1]
                Y = [int]$Matches[2]
                W = [int]$Matches[3]
                H = [int]$Matches[4]
            }
        }
    }
    return $latest
}

# F33-3/4: locate a collapsible section header by its stable internal key
# (e.g., "effects.shadow", "effects.overlay", "effects.background").
# Returns @{ X; Y; W; H } in client coords, or $null if the header never
# rendered (selection might be a container with no Effects sections, or
# the inspector might be closed). Used by scenarios that need to expand
# a collapsed section before its body's field-rects emit.
function Get-HeaderRect {
    param(
        [Parameter(Mandatory=$true)][string]$TracePath,
        [Parameter(Mandatory=$true)][string]$Key
    )
    if (-not (Test-Path $TracePath)) { return $null }
    $keyPat  = [regex]::Escape($Key)
    $pattern = "header-rect key=$keyPat collapsed=\d+ x=(\d+) y=(\d+) w=(\d+) h=(\d+)"
    $latest = $null
    foreach ($line in Get-Content $TracePath) {
        if ($line -match $pattern) {
            $latest = @{
                X = [int]$Matches[1]
                Y = [int]$Matches[2]
                W = [int]$Matches[3]
                H = [int]$Matches[4]
            }
        }
    }
    return $latest
}

# A slider's typed value (the number on the line above the slider), from the latest
# slider-value-rect trace line. Returns @{X;Y;W;H} or $null.
function Get-SliderValueRect {
    param(
        [Parameter(Mandatory=$true)][string]$TracePath,
        [Parameter(Mandatory=$true)][string]$FieldId,
        [string]$Zone = $null
    )
    if (-not (Test-Path $TracePath)) { return $null }
    $zonePat = if ($Zone) { [regex]::Escape($Zone) } else { '[^"]*' }
    $pattern = "slider-value-rect field=$FieldId zone=`"$zonePat`" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
    $latest = $null
    foreach ($line in Get-Content $TracePath) {
        if ($line -match $pattern) {
            $latest = @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
        }
    }
    return $latest
}

# One choice of an inspector segmented control (e.g. Shadow Side "Left"), from the latest
# segment-rect trace line. Returns @{X;Y;W;H;Chosen} or $null.
function Get-SegmentRect {
    param(
        [Parameter(Mandatory=$true)][string]$TracePath,
        [Parameter(Mandatory=$true)][string]$FieldId,
        [Parameter(Mandatory=$true)][string]$Choice,
        [string]$Zone = $null
    )
    if (-not (Test-Path $TracePath)) { return $null }
    $zonePat = if ($Zone) { [regex]::Escape($Zone) } else { '[^"]*' }
    $choicePat = [regex]::Escape($Choice)
    $pattern = "segment-rect field=$FieldId choice=`"$choicePat`" chosen=(\d) zone=`"$zonePat`" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
    $latest = $null
    foreach ($line in Get-Content $TracePath) {
        if ($line -match $pattern) {
            $latest = @{
                Chosen = [int]$Matches[1]
                X = [int]$Matches[2]
                Y = [int]$Matches[3]
                W = [int]$Matches[4]
                H = [int]$Matches[5]
            }
        }
    }
    return $latest
}

function Click-At {
    param([IntPtr]$Hwnd, [int]$X, [int]$Y)
    $lp = MakeLParam $X $Y
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONDOWN, [IntPtr]$script:MK_LBUTTON, $lp) | Out-Null
    Start-Sleep -Milliseconds 60    # input pacing: a press held as long as a hand holds it
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONUP, [IntPtr]0, $lp) | Out-Null
    Start-Sleep -Milliseconds 200   # input pacing: every test's clicks keep the same rhythm
}

# ─── PART 1b — WM_APP test-command posters ────────────────────────────
# Ctrl+Z / Ctrl+Y for the content editor, without SendInput. PostMessageW targets the main
# HWND — main.cpp's WndProc owns the WM_APP gate. Dispatch
# self-gates on Editor_InspectorTraceEnabled (= GLAZELINE_INSPECTOR_TRACE env); Boot-Editor
# sets that env every run, so the gate is always open under F42.
#
# Each helper waits for the editor (Settle-Editor) so the result is drawn before the
# scenario's next assertion.
function Post-TestCommand-Undo {
    param([IntPtr]$Hwnd)
    [SmokeP]::PostMessageW($Hwnd, $script:WM_APP_TEST_UNDO, [IntPtr]0, [IntPtr]0) | Out-Null
    Settle-Editor -Hwnd $Hwnd -FallbackMs 200
}
function Post-TestCommand-Redo {
    param([IntPtr]$Hwnd)
    [SmokeP]::PostMessageW($Hwnd, $script:WM_APP_TEST_REDO, [IntPtr]0, [IntPtr]0) | Out-Null
    Settle-Editor -Hwnd $Hwnd -FallbackMs 200
}

function Click-Field {
    param([IntPtr]$Hwnd, [hashtable]$Rect)
    if ($null -eq $Rect) { throw "Click-Field: rect is null (Get-FieldRect found no match)" }
    $cx = $Rect.X + [int]($Rect.W / 2)
    $cy = $Rect.Y + [int]($Rect.H / 2)
    Click-At -Hwnd $Hwnd -X $cx -Y $cy
}

# Mouse wheel over a client point: notches > 0 scroll up, < 0 down (WM_MOUSEWHEEL takes
# screen coordinates).
function Scroll-Wheel {
    param([IntPtr]$Hwnd, [int]$X, [int]$Y, [int]$Notches)
    $pt = New-Object SmokeP+POINT
    $pt.X = $X; $pt.Y = $Y
    [SmokeP]::ClientToScreen($Hwnd, [ref]$pt) | Out-Null
    $delta = if ($Notches -lt 0) { -120 } else { 120 }
    $wp = [IntPtr](([int64]($delta -band 0xFFFF)) -shl 16)
    $lp = [IntPtr](([int64]($pt.Y -band 0xFFFF) -shl 16) -bor ($pt.X -band 0xFFFF))
    for ($i = 0; $i -lt [Math]::Abs($Notches); ++$i) {
        [SmokeP]::SendMessageW($Hwnd, 0x020A, $wp, $lp) | Out-Null
        Start-Sleep -Milliseconds 40   # input pacing: one notch at a time, as a wheel turns
    }
    Settle-Editor -Hwnd $Hwnd -FallbackMs 300
}

function Press-Key {
    param([IntPtr]$Hwnd, [int]$Vk)
    [SmokeP]::PostMessageW($Hwnd, $script:WM_KEYDOWN, [IntPtr]$Vk, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 30   # input pacing: key held
    [SmokeP]::PostMessageW($Hwnd, $script:WM_KEYUP,   [IntPtr]$Vk, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 80   # input pacing: between keys
}

function Type-Text {
    param([IntPtr]$Hwnd, [string]$Text)
    foreach ($ch in $Text.ToCharArray()) {
        [SmokeP]::PostMessageW($Hwnd, $script:WM_CHAR, [IntPtr][int]$ch, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 30   # input pacing: typing speed
    }
    Start-Sleep -Milliseconds 100      # input pacing: after the last character
}

# ── Pixel-capture primitives ──────────────────────────────────────────
#
# Capture-Window saves a full outer-window PNG (title bar + borders + client area).
# Capture-Rect saves a client-coord region (the shape Get-FieldRect / Get-HeaderRect
# return), translating client→screen via ClientToScreen so the cropped PNG corresponds
# exactly to the rect emitted by the inspector trace.
#
# OUTPUT: PNG to -OutPath. Parent directory is auto-created on first call. Same convention
# as scenarios' $tracePath / $shotPath naming — typically
# $PSScriptRoot\_runs\<scenarioName>.<label>.png. _runs/ is fully gitignored (.gitignore:
# tests/_runs/).
#
# SCOPE: capture-to-file for HUMAN review. No assertion, no pixel-diff, no baseline
# machinery — F41's structural-dump gate handles automated regression coverage. README at
# tests/README.md defers pixel-diff explicitly ("reserved for a future slice if a
# pure-pixel regression actually slips through both gates").
#
# DPI / MULTI-MONITOR HAZARD (current limitation, NOT a guarantee):
#   - glazeline.exe is per-monitor-v1 DPI aware (main.cpp SetProcessDPIAware) so the app
#     sees physical pixels and Boot-Editor's MoveWindow(80, 80, W, H) lands an outer-window
#     of exactly W×H physical pixels on a 100%-scale display.
#   - System.Drawing.Graphics.CopyFromScreen historically does NOT honor per-monitor DPI
#     inside pwsh. At >100% scaling (a typical 4K laptop) captures can silently misalign or
#     clip. Multi-monitor setups with MIXED scaling compound the hazard.
#   - These helpers are validated on the dev's 100%-scaling primary monitor only.
#     Windows.Graphics.Capture, .NET 6+) or per-monitor scaling math here. Until then:
#     trust the captures on this dev's setup, flag if a CI runner produces obviously-wrong
#     dimensions.

function Capture-Window {
    param(
        [Parameter(Mandatory=$true)] [IntPtr]$Hwnd,
        [Parameter(Mandatory=$true)] [string]$OutPath
    )
    # Settle one render frame so any post-input invalidation has flushed
    # before the screenshot lands (mirrors Click-At's 200ms post-settle).
    Start-Sleep -Milliseconds 200   # capture window: fades that write no trace line finish

    $r = New-Object SmokeP+RECT
    [SmokeP]::GetWindowRect($Hwnd, [ref]$r) | Out-Null
    $w = $r.Right  - $r.Left
    $h = $r.Bottom - $r.Top

    $parent = Split-Path -Parent $OutPath
    if ($parent -and -not (Test-Path $parent)) {
        New-Item -ItemType Directory -Path $parent -Force | Out-Null
    }

    $bmp = New-Object System.Drawing.Bitmap $w, $h
    $g   = [System.Drawing.Graphics]::FromImage($bmp)
    try {
        $g.CopyFromScreen($r.Left, $r.Top, 0, 0,
                          [System.Drawing.Size]::new($w, $h))
        $bmp.Save($OutPath, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        $g.Dispose(); $bmp.Dispose()
    }
    Write-Host ("Screenshot: {0}  ({1}x{2})" -f $OutPath, $w, $h)
}

function Capture-Rect {
    param(
        [Parameter(Mandatory=$true)] [IntPtr]$Hwnd,
        [Parameter(Mandatory=$true)] [hashtable]$Rect,
        [Parameter(Mandatory=$true)] [string]$OutPath
    )
    # Accepts the @{X;Y;W;H} client-coord hashtable Get-FieldRect /
    # Get-HeaderRect emit. ClientToScreen translates the origin so
    # CopyFromScreen lands on the exact pixels the trace named — no
    # title-bar offset, no manual transformation needed by the caller.
    foreach ($k in @('X','Y','W','H')) {
        if (-not $Rect.ContainsKey($k)) {
            throw "Capture-Rect: Rect must have X/Y/W/H keys (missing $k; got: $($Rect.Keys -join ','))"
        }
    }
    Start-Sleep -Milliseconds 200   # capture window: fades that write no trace line finish

    $pt = New-Object SmokeP+POINT
    $pt.X = [int]$Rect.X
    $pt.Y = [int]$Rect.Y
    [SmokeP]::ClientToScreen($Hwnd, [ref]$pt) | Out-Null

    $w = [int]$Rect.W
    $h = [int]$Rect.H

    $parent = Split-Path -Parent $OutPath
    if ($parent -and -not (Test-Path $parent)) {
        New-Item -ItemType Directory -Path $parent -Force | Out-Null
    }

    $bmp = New-Object System.Drawing.Bitmap $w, $h
    $g   = [System.Drawing.Graphics]::FromImage($bmp)
    try {
        $g.CopyFromScreen($pt.X, $pt.Y, 0, 0,
                          [System.Drawing.Size]::new($w, $h))
        $bmp.Save($OutPath, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        $g.Dispose(); $bmp.Dispose()
    }
    Write-Host ("Screenshot: {0}  ({1}x{2})" -f $OutPath, $w, $h)
}

function Expect-Trace {
    param([string]$TracePath, [string]$Pattern, [string]$VName = "")
    $lines = if (Test-Path $TracePath) { Get-Content $TracePath } else { @() }
    $match = $lines | Where-Object { $_ -match $Pattern } | Select-Object -First 1
    $ok = $null -ne $match
    $label = if ($VName) { "  $VName " } else { "  expect " }
    # Write-Host (not Write-Output) so the printed line doesn't end up
    # in the return-value pipeline -- callers do `$results += Expect-Trace ...`
    # and want only the bool, not the bool + the label string.
    if ($ok) { Write-Host "${label}PASS  /$Pattern/" }
    else     { Write-Host "${label}FAIL  expected /$Pattern/ (no match)" }
    return $ok
}

function Refute-Trace {
    param([string]$TracePath, [string]$Pattern, [string]$VName = "")
    $lines = if (Test-Path $TracePath) { Get-Content $TracePath } else { @() }
    $match = $lines | Where-Object { $_ -match $Pattern } | Select-Object -First 1
    $ok = $null -eq $match
    $label = if ($VName) { "  $VName " } else { "  refute " }
    if ($ok) { Write-Host "${label}PASS  /$Pattern/ absent" }
    else     { Write-Host "${label}FAIL  unexpected /$Pattern/: $match" }
    return $ok
}

# The clipboard belongs to the person at the computer. A test that copies saves every
# format on it first and puts them back after, so a run never leaves it changed.
# Save-UserClipboard returns a snapshot; Restore-UserClipboard puts it back.
function Save-UserClipboard {
    Add-Type -AssemblyName System.Windows.Forms -ErrorAction SilentlyContinue
    $snap = New-Object System.Windows.Forms.DataObject
    $src = [System.Windows.Forms.Clipboard]::GetDataObject()
    if ($null -eq $src) { return $snap }
    foreach ($fmt in $src.GetFormats($false)) {
        try {
            $data = $src.GetData($fmt, $false)
            if ($null -ne $data) { $snap.SetData($fmt, $false, $data) }
        } catch { }   # some formats only the owning app can render; skip them
    }
    return $snap
}
function Restore-UserClipboard {
    param($Snapshot)
    if ($null -eq $Snapshot) { return }
    Add-Type -AssemblyName System.Windows.Forms -ErrorAction SilentlyContinue
    if ($Snapshot.GetFormats().Length -eq 0) { [System.Windows.Forms.Clipboard]::Clear(); return }
    # copy=$true keeps the data after this process exits; retry while another app holds it.
    [System.Windows.Forms.Clipboard]::SetDataObject($Snapshot, $true, 10, 100)
}

# Windows refuses SetForegroundWindow from a process that hasn't had the
# last input (the foreground lock), e.g. when the run is started from a
# terminal nobody is typing in. A lone Alt tap counts as input and lifts
# the lock; it is sent only when the plain call didn't take.
function Request-Foreground {
    param([Parameter(Mandatory=$true)][IntPtr]$Hwnd)
    [SmokeP]::SetForegroundWindow($Hwnd) | Out-Null
    if ([SmokeP]::GetForegroundWindow() -eq $Hwnd) { return }
    $VK_MENU = 0x12
    [SmokeP]::SendKeyEvent([uint16]$VK_MENU, $false) | Out-Null
    [SmokeP]::SendKeyEvent([uint16]$VK_MENU, $true)  | Out-Null
    [SmokeP]::SetForegroundWindow($Hwnd) | Out-Null
}

# Dblclk via the LBDOWN-LBUP-LBDBLCLK-LBUP PostMessage sequence the v6 harness validated.
# CS_DBLCLKS is set on the editor's window class (main.cpp), so WM_LBUTTONDBLCLK reaches
# WndProc unmodified. Returns nothing; a double-click on a zone in Design enters Content
# mode, so callers read the "[editor] mode=" trace (Get-EditorMode).
function DblClick-At {
    param([IntPtr]$Hwnd, [int]$X, [int]$Y)
    $WM_LBUTTONDBLCLK = 0x0203
    $lp = MakeLParam $X $Y
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONDOWN,
        [IntPtr]$script:MK_LBUTTON, $lp) | Out-Null
    Start-Sleep -Milliseconds 30   # double-click interval: inside the system's double-click time
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONUP,
        [IntPtr]0, $lp) | Out-Null
    Start-Sleep -Milliseconds 30   # double-click interval
    [SmokeP]::PostMessageW($Hwnd, $WM_LBUTTONDBLCLK,
        [IntPtr]$script:MK_LBUTTON, $lp) | Out-Null
    Start-Sleep -Milliseconds 50   # double-click interval
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONUP,
        [IntPtr]0, $lp) | Out-Null
}

# ─── Free sizing (2b) ─────────────────────────────────────────────────
# Latest zone-rect trace line for a zone (Editor_TraceZoneRects): its client rect and
# what its file says about its size. Main = "flex:1.000" / "size:100" / "auto" / "root";
# CW / CH = authored cross width / height, or "-".
function Get-ZoneRect {
    param(
        [Parameter(Mandatory=$true)][string]$TracePath,
        [Parameter(Mandatory=$true)][string]$Zone
    )
    if (-not (Test-Path $TracePath)) { return $null }
    $zonePat = [regex]::Escape($Zone)
    $pattern = "zone-rect idx=(\d+) zone=`"$zonePat`" parent=(-?\d+) slot=(-?\d+) main=(\S+) cw=(\S+) ch=(\S+) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)(?: span=(\d+)x(\d+))?"
    $latest = $null
    foreach ($line in Get-Content $TracePath) {
        if ($line -match $pattern) {
            $latest = @{
                Idx = [int]$Matches[1]; Parent = [int]$Matches[2]; Slot = [int]$Matches[3]
                Main = $Matches[4]; CW = $Matches[5]; CH = $Matches[6]
                X = [int]$Matches[7]; Y = [int]$Matches[8]
                W = [int]$Matches[9]; H = [int]$Matches[10]
                ColSpan = $(if ($Matches[11]) { [int]$Matches[11] } else { 1 })
                RowSpan = $(if ($Matches[12]) { [int]$Matches[12] } else { 1 })
            }
        }
    }
    return $latest
}

# The newest layout in the trace: every zone-rect line of the last block (a block starts at
# idx=0), each with the zone-drawn line the renderer emits after it for a leaf zone, plus the
# latest brand / clock chrome-rect and strip-size lines. Returns
#   @{ Zones = @( @{Idx; Zone; Parent; X; Y; W; H; Leaf; Drawn} ... ) sorted by Idx
#      Brand; Clock          @{X; Y; W; H}, or $null when absent or zero width (hidden)
#      Zoom; Overlay }       from strip-size, or $null
# Drawn is @{X; Y; W; H; VisX; VisW} or $null (VisX/VisW: the part that shows, after the cut at
# the brand, the clock and an overflowed container's edge). Leaf means no other rect names this
# one as its parent.
function Get-StripLayout {
    param([Parameter(Mandatory=$true)][string]$TracePath)
    if (-not (Test-Path $TracePath)) { return $null }
    $rectPat   = 'zone-rect idx=(\d+) zone="([^"]*)" parent=(-?\d+) slot=-?\d+ main=\S+ cw=\S+ ch=\S+ x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $drawnPat  = 'zone-drawn idx=(\d+) zone="([^"]*)" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)(?: vis_x=(-?\d+) vis_w=(\d+))?'
    $chromePat = 'chrome-rect which=(brand|clock) stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $stripPat  = 'strip-size .* zoom=([\d.]+) overlay=(\d)'
    $rects = @{}; $drawn = @{}; $chrome = @{}; $zoom = $null; $overlay = $null
    foreach ($line in Get-Content $TracePath) {
        if ($line -match $rectPat) {
            $i = [int]$Matches[1]
            if ($i -eq 0) { $rects = @{}; $drawn = @{} }
            $rects[$i] = @{ Idx = $i; Zone = $Matches[2]; Parent = [int]$Matches[3]
                            X = [int]$Matches[4]; Y = [int]$Matches[5]
                            W = [int]$Matches[6]; H = [int]$Matches[7] }
        } elseif ($line -match $drawnPat) {
            $drawn[[int]$Matches[1]] = @{ Zone = $Matches[2]; X = [int]$Matches[3]; Y = [int]$Matches[4]
                                          W = [int]$Matches[5]; H = [int]$Matches[6]
                                          VisX = $(if ($Matches[7]) { [int]$Matches[7] } else { $null })
                                          VisW = $(if ($Matches[8]) { [int]$Matches[8] } else { $null }) }
        } elseif ($line -match $chromePat) {
            $chrome[$Matches[1]] = @{ X = [int]$Matches[2]; Y = [int]$Matches[3]
                                      W = [int]$Matches[4]; H = [int]$Matches[5] }
        } elseif ($line -match $stripPat) {
            $zoom = [double]$Matches[1]; $overlay = [int]$Matches[2]
        }
    }
    $parents = @{}
    foreach ($r in $rects.Values) { $parents[$r.Parent] = $true }
    $zones = @()
    foreach ($i in ($rects.Keys | Sort-Object)) {
        $r = $rects[$i]
        $r.Leaf  = -not $parents.ContainsKey($i)
        $r.Drawn = $(if ($drawn.ContainsKey($i)) { $drawn[$i] } else { $null })
        $zones += $r
    }
    $brand = $chrome["brand"]; $clock = $chrome["clock"]
    if ($brand -and $brand.W -le 0) { $brand = $null }
    if ($clock -and $clock.W -le 0) { $clock = $null }
    return @{ Zones = $zones; Brand = $brand; Clock = $clock; Zoom = $zoom; Overlay = $overlay }
}

# Number from a Main value ("flex:1.250" -> 1.25, "size:100" -> 100); $null for auto/root.
function Get-MainValue([string]$Main) {
    if ($Main -match '^(flex|size):(-?[\d.]+)$') { return [double]$Matches[2] }
    return $null
}

# A left-button drag from (X0,Y0) to (X1,Y1) in Steps mouse moves, as posted messages.
function Drag-Mouse {
    param([IntPtr]$Hwnd, [int]$X0, [int]$Y0, [int]$X1, [int]$Y1, [int]$Steps = 6)
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONDOWN, [IntPtr]$script:MK_LBUTTON,
                           (MakeLParam $X0 $Y0)) | Out-Null
    Start-Sleep -Milliseconds 60   # input pacing: press, then move
    for ($i = 1; $i -le $Steps; ++$i) {
        $x = [int][Math]::Round($X0 + ($X1 - $X0) * $i / $Steps)
        $y = [int][Math]::Round($Y0 + ($Y1 - $Y0) * $i / $Steps)
        [SmokeP]::PostMessageW($Hwnd, $script:WM_MOUSEMOVE, [IntPtr]$script:MK_LBUTTON,
                               (MakeLParam $x $y)) | Out-Null
        Start-Sleep -Milliseconds 30   # input pacing: the pointer's speed
    }
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONUP, [IntPtr]0,
                           (MakeLParam $X1 $Y1)) | Out-Null
    Settle-Editor -Hwnd $Hwnd -FallbackMs 300
}

# The middle of the part of a zone's traced rect that the brand and clock leave showing (a
# click selects what is drawn on top, and they are drawn over the zones they cover).
# Returns @{X; Y; Rect}.
function Get-ZonePoint {
    param([string]$TracePath, [string]$Zone)
    $r = Get-ZoneRect -TracePath $TracePath -Zone $Zone
    if ($null -eq $r) { throw "Get-ZonePoint: no zone-rect for '$Zone'" }
    $x0 = $r.X; $x1 = $r.X + $r.W
    foreach ($which in @("brand", "clock")) {
        $c = Select-String -Path $TracePath -Pattern "chrome-rect which=$which stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)" |
             Select-Object -Last 1
        if (-not $c) { continue }
        $g = $c.Matches[0].Groups
        $cx0 = [int]$g[1].Value; $cy0 = [int]$g[2].Value
        $cx1 = $cx0 + [int]$g[3].Value; $cy1 = $cy0 + [int]$g[4].Value
        if ($cx1 -le $cx0 -or $cy0 -ge $r.Y + $r.H -or $cy1 -le $r.Y) { continue }
        if ($cx0 -le $x0 -and $cx1 -gt $x0) { $x0 = $cx1 }      # covers the zone's left part
        if ($cx1 -ge $x1 -and $cx0 -lt $x1) { $x1 = $cx0 }      # covers the zone's right part
    }
    if ($x1 -le $x0) { throw "Get-ZonePoint: '$Zone' is wholly under the brand or clock" }
    return @{ X = [int](($x0 + $x1) / 2); Y = $r.Y + [int]($r.H / 2); Rect = $r }
}

# Select a zone by clicking its visible middle (Get-ZonePoint). Returns the zone rect.
function Select-Zone {
    param([IntPtr]$Hwnd, [string]$TracePath, [string]$Zone)
    $p = Get-ZonePoint -TracePath $TracePath -Zone $Zone
    Click-At -Hwnd $Hwnd -X $p.X -Y $p.Y
    Settle-Editor -Hwnd $Hwnd -FallbackMs 200
    return $p.Rect
}

# ─── Content mode ─────────────────────────────────────────────────────
# The newest "[editor] mode=<Design|Content> zone=..." line: @{Mode; Zone}, or $null.
function Get-EditorMode {
    param([string]$TracePath)
    $t = Select-String -Path $TracePath -Pattern '\[editor\] mode=(\w+) zone="([^"]*)"' | Select-Object -Last 1
    if (-not $t) { return $null }
    return @{ Mode = $t.Matches[0].Groups[1].Value; Zone = $t.Matches[0].Groups[2].Value }
}

# How many trace lines match a pattern.
function Count-TraceLines {
    param([string]$TracePath, [string]$Pattern)
    return @(Select-String -Path $TracePath -Pattern $Pattern).Count
}

# Double-click a zone's visible middle in Design (enters Content mode on it).
function DblClick-Zone {
    param([IntPtr]$Hwnd, [string]$TracePath, [string]$Zone)
    $p = Get-ZonePoint -TracePath $TracePath -Zone $Zone
    DblClick-At -Hwnd $Hwnd -X $p.X -Y $p.Y
    Settle-Editor -Hwnd $Hwnd -FallbackMs 500
}

# Centre of one Content mode control from the newest "[content] hosted" line (e.g. "chip0",
# "text", "strip"): @{X; Y}, or $null.
function Get-HostedPoint {
    param([string]$TracePath, [string]$Name)
    $t = Select-String -Path $TracePath -Pattern ('\[content\] hosted .*\b' + [regex]::Escape($Name) + '=(-?\d+),(-?\d+)') |
         Select-Object -Last 1
    if (-not $t) { return $null }
    return @{ X = [int]$t.Matches[0].Groups[1].Value; Y = [int]$t.Matches[0].Groups[2].Value }
}

# Click a top bar mode word ("Design", "Content").
function Click-EditorMode {
    param([IntPtr]$Hwnd, [string]$TracePath, [string]$Label)
    $t = Select-String -Path $TracePath -Pattern ('\[editor\] mode-rect label="' + $Label + '" chosen=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') |
         Select-Object -Last 1
    if (-not $t) { throw "Click-EditorMode: no mode-rect for $Label" }
    $g = $t.Matches[0].Groups
    Click-At -Hwnd $Hwnd -X ([int]$g[1].Value + [int]([int]$g[3].Value / 2)) -Y ([int]$g[2].Value + [int]([int]$g[4].Value / 2))
    Settle-Editor -Hwnd $Hwnd -FallbackMs 500
}

# In Content mode: select the first item and type into its text.
function Type-IntoFirstItem {
    param([IntPtr]$Hwnd, [string]$TracePath, [string]$Text)
    $chip = Get-HostedPoint -TracePath $TracePath -Name "chip0"
    if ($null -eq $chip) { throw "Type-IntoFirstItem: no chip0 in Content mode's layout" }
    Click-At -Hwnd $Hwnd -X $chip.X -Y $chip.Y
    Settle-Editor -Hwnd $Hwnd -FallbackMs 400
    $tf = Get-HostedPoint -TracePath $TracePath -Name "text"
    if ($null -eq $tf) { throw "Type-IntoFirstItem: no text field after selecting chip0" }
    Click-At -Hwnd $Hwnd -X $tf.X -Y $tf.Y
    Settle-Editor -Hwnd $Hwnd -FallbackMs 300
    Type-Text -Hwnd $Hwnd -Text $Text
    Settle-Editor -Hwnd $Hwnd -FallbackMs 400
}

# ─── Text pixels ──────────────────────────────────────────────────────
# How many pixels of each client rect are text-bright (any channel above $Level), from one
# screen capture of the rects' bounding box. Zone backgrounds and overlays stay far below
# the level; text, badges and icons are well above it. Rects are @{X;Y;W;H}; returns an
# array of counts in the same order.
Add-Type -ErrorAction SilentlyContinue @'
public static class SmokePixels {
    // px: 32-bit BGRA rows of `stride` bytes; rects: x, y, w, h per rect.
    public static int[] CountBright(byte[] px, int stride, int w, int h, int[] rects, int level) {
        int n = rects.Length / 4;
        int[] counts = new int[n];
        for (int k = 0; k < n; ++k) {
            int x0 = System.Math.Max(0, rects[4*k]),     y0 = System.Math.Max(0, rects[4*k+1]);
            int x1 = System.Math.Min(w, rects[4*k] + rects[4*k+2]);
            int y1 = System.Math.Min(h, rects[4*k+1] + rects[4*k+3]);
            int c = 0;
            for (int y = y0; y < y1; ++y) {
                int row = y * stride;
                for (int x = x0; x < x1; ++x) {
                    int i = row + 4 * x;
                    if (px[i] > level || px[i+1] > level || px[i+2] > level) ++c;
                }
            }
            counts[k] = c;
        }
        return counts;
    }
}
'@

function Get-BrightPixelCounts {
    param([IntPtr]$Hwnd, [object[]]$Rects, [int]$Level = 110)
    if ($Rects.Count -eq 0) { return @() }
    $minX = ($Rects | ForEach-Object { $_.X } | Measure-Object -Minimum).Minimum
    $minY = ($Rects | ForEach-Object { $_.Y } | Measure-Object -Minimum).Minimum
    $maxX = ($Rects | ForEach-Object { $_.X + $_.W } | Measure-Object -Maximum).Maximum
    $maxY = ($Rects | ForEach-Object { $_.Y + $_.H } | Measure-Object -Maximum).Maximum
    $w = [int]($maxX - $minX); $h = [int]($maxY - $minY)
    if ($w -le 0 -or $h -le 0) { return ,(New-Object int[] $Rects.Count) }
    $pt = New-Object SmokeP+POINT
    $pt.X = [int]$minX; $pt.Y = [int]$minY
    [SmokeP]::ClientToScreen($Hwnd, [ref]$pt) | Out-Null
    $fmt = [System.Drawing.Imaging.PixelFormat]::Format32bppArgb
    $bmp = New-Object System.Drawing.Bitmap $w, $h, $fmt
    try {
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        try { $g.CopyFromScreen($pt.X, $pt.Y, 0, 0, [System.Drawing.Size]::new($w, $h)) } finally { $g.Dispose() }
        $bd = $bmp.LockBits([System.Drawing.Rectangle]::new(0, 0, $w, $h),
                            [System.Drawing.Imaging.ImageLockMode]::ReadOnly, $fmt)
        $px = New-Object byte[] ($bd.Stride * $h)
        [System.Runtime.InteropServices.Marshal]::Copy($bd.Scan0, $px, 0, $px.Length)
        $stride = $bd.Stride
        $bmp.UnlockBits($bd)
    } finally { $bmp.Dispose() }
    $flat = New-Object int[] (4 * $Rects.Count)
    for ($k = 0; $k -lt $Rects.Count; ++$k) {
        $flat[4*$k]   = [int]($Rects[$k].X - $minX); $flat[4*$k+1] = [int]($Rects[$k].Y - $minY)
        $flat[4*$k+2] = [int]$Rects[$k].W;           $flat[4*$k+3] = [int]$Rects[$k].H
    }
    return ,([SmokePixels]::CountBright($px, $stride, $w, $h, $flat, $Level))
}

# ─── Moves ────────────────────────────────────────────────────────────
# The newest layout once every leaf is drawn where it was compiled (move tweens finished).
# Returns Get-StripLayout's shape, or the last one read when it never settles.
function Wait-StripSettled {
    param([string]$TracePath, [int]$Tries = 60, [int]$StepMs = 50)
    $layout = $null
    for ($t = 0; $t -lt $Tries; ++$t) {
        Start-Sleep -Milliseconds $StepMs   # poll interval
        $layout = Get-StripLayout -TracePath $TracePath
        if ($null -eq $layout) { continue }
        $leaves = @($layout.Zones | Where-Object { $_.Leaf -and $_.Zone })
        $settled = $leaves.Count -gt 0
        foreach ($z in $leaves) {
            $d = $z.Drawn
            if ($null -eq $d -or [Math]::Abs($d.X - $z.X) -gt 1 -or [Math]::Abs($d.Y - $z.Y) -gt 1 -or
                [Math]::Abs($d.W - $z.W) -gt 1 -or [Math]::Abs($d.H - $z.H) -gt 1) { $settled = $false; break }
        }
        if ($settled) { return $layout }
    }
    return $layout
}

# Select layout rect $Idx with the keyboard: '\' clears the selection, each ']' steps to the
# next rect (the first press selects rect 0).
function Select-RectIdx {
    param([IntPtr]$Hwnd, [int]$Idx)
    $VK_OEM_5 = 0xDC; $VK_OEM_6 = 0xDD
    Press-Key -Hwnd $Hwnd -Vk $VK_OEM_5
    for ($i = 0; $i -le $Idx; ++$i) { Press-Key -Hwnd $Hwnd -Vk $VK_OEM_6 }
    Settle-Editor -Hwnd $Hwnd -FallbackMs 150
}

# Click a tool row button ("Move left", "Move right", ...) from its newest tool-rect line.
function Click-ToolButton {
    param([IntPtr]$Hwnd, [string]$TracePath, [string]$Label)
    $pat = "tool-rect label=`"$([regex]::Escape($Label))`" x=(\d+) y=(\d+) w=(\d+) h=(\d+)"
    $t = Select-String -Path $TracePath -Pattern $pat | Select-Object -Last 1
    if (-not $t) { throw "Click-ToolButton: no tool-rect for '$Label'" }
    $g = $t.Matches[0].Groups
    Click-At -Hwnd $Hwnd -X ([int]$g[1].Value + [int]([int]$g[3].Value / 2)) -Y ([int]$g[2].Value + [int]([int]$g[4].Value / 2))
    Settle-Editor -Hwnd $Hwnd -FallbackMs 250
}

# Text pixels a leaf zone shows: the most bright pixels inside the part of it that shows
# (its zone-drawn vis rect, inset by $Inset), over up to $Tries captures (slides change and
# tickers scroll). Stops early once a capture reaches $Enough.
function Get-ZoneTextPixels {
    param([IntPtr]$Hwnd, [object]$Zone, [int]$Tries = 6, [int]$Enough = 40, [int]$Inset = 3)
    $d = $Zone.Drawn
    $x = $(if ($null -ne $d -and $null -ne $d.VisX) { $d.VisX } else { $Zone.X })
    $w = $(if ($null -ne $d -and $null -ne $d.VisW) { $d.VisW } else { $Zone.W })
    $r = @{ X = $x + $Inset; Y = $Zone.Y + $Inset; W = $w - 2 * $Inset; H = $Zone.H - 2 * $Inset }
    if ($r.W -le 0 -or $r.H -le 0) { return 0 }
    $best = 0
    for ($t = 0; $t -lt $Tries; ++$t) {
        $c = (Get-BrightPixelCounts -Hwnd $Hwnd -Rects @($r))[0]
        if ($c -gt $best) { $best = $c }
        if ($best -ge $Enough) { break }
        Start-Sleep -Milliseconds 200   # time: the next slide or scroll position
    }
    return $best
}

# A fresh copy of assets/ in tests\_runs\<Name>_data for a test to read and write.
function New-AssetsCopy {
    param([string]$Name)
    $data = Join-Path $PSScriptRoot "_runs\${Name}_data"
    if (Test-Path $data) { Remove-Item -Recurse -Force $data }
    New-Item -ItemType Directory -Path $data -Force | Out-Null
    Copy-Item (Join-Path $PSScriptRoot "..\assets\*") $data -Recurse -Force
    return [System.IO.Path]::GetFullPath($data)
}

# A left-button drag with the real cursor (SetCursorPos + mouse_event), for gestures that
# hold mouse capture through the drag, which posted messages cannot. The window is brought
# to the front first; the cursor goes back where it was afterwards. Client coordinates.
Add-Type -ErrorAction SilentlyContinue @'
using System;
using System.Runtime.InteropServices;
public static class SmokeMouse {
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [StructLayout(LayoutKind.Sequential)] public struct PT { public int X, Y; }
    [DllImport("user32.dll")] public static extern bool GetCursorPos(out PT p);
    [DllImport("user32.dll")] public static extern void mouse_event(uint flags, int dx, int dy, uint data, UIntPtr extra);
    public const uint LEFTDOWN = 0x0002, LEFTUP = 0x0004;
}
'@
function Drag-RealMouse {
    param([IntPtr]$Hwnd, [int]$X0, [int]$Y0, [int]$X1, [int]$Y1, [int]$Steps = 16, [int]$StepMs = 25)
    $saved = New-Object SmokeMouse+PT
    [SmokeMouse]::GetCursorPos([ref]$saved) | Out-Null
    Request-Foreground -Hwnd $Hwnd
    $p0 = New-Object SmokeP+POINT; $p0.X = $X0; $p0.Y = $Y0
    $p1 = New-Object SmokeP+POINT; $p1.X = $X1; $p1.Y = $Y1
    [SmokeP]::ClientToScreen($Hwnd, [ref]$p0) | Out-Null
    [SmokeP]::ClientToScreen($Hwnd, [ref]$p1) | Out-Null
    try {
        # Real-cursor input is not ordered with posted messages (Sync-Editor's key-up can
        # overtake it), so these pauses stay: real input pacing.
        [SmokeMouse]::SetCursorPos($p0.X, $p0.Y) | Out-Null
        Start-Sleep -Milliseconds 80    # real input pacing: hover before the press
        [SmokeMouse]::mouse_event([SmokeMouse]::LEFTDOWN, 0, 0, 0, [UIntPtr]::Zero)
        Start-Sleep -Milliseconds 80    # real input pacing: press, then move
        for ($i = 1; $i -le $Steps; ++$i) {
            $x = [int][Math]::Round($p0.X + ($p1.X - $p0.X) * $i / $Steps)
            $y = [int][Math]::Round($p0.Y + ($p1.Y - $p0.Y) * $i / $Steps)
            [SmokeMouse]::SetCursorPos($x, $y) | Out-Null
            Start-Sleep -Milliseconds $StepMs   # real input pacing: the pointer's speed
        }
        Start-Sleep -Milliseconds 150   # real input pacing: rest before the release
    } finally {
        [SmokeMouse]::mouse_event([SmokeMouse]::LEFTUP, 0, 0, 0, [UIntPtr]::Zero)
        Start-Sleep -Milliseconds 300   # real input: the release reaches the window
        [SmokeMouse]::SetCursorPos($saved.X, $saved.Y) | Out-Null
    }
}
