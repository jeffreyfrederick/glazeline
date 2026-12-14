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
#   Expect-Trace     $TracePath $Pattern [$VName]
#   Refute-Trace     $TracePath $Pattern [$VName]
#                    Assertion helpers. Both print a labeled PASS/FAIL
#                    line and return $true/$false so the scenario can
#                    collect results and emit a summary.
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

    // dock title verification. The dock's title
    // string ("Edit content — <zoneId>") is the provable-hit
    // signal for content-edit scenarios: a successful AttachTo
    // Dock + DockOpen sets it via the DockWindowDescriptor's
    // title field, so a title-match against the expected zone-id
    // fragment is the "the c2 code path was reached" assertion
    // the v6 vacuous-gate lesson codified. Returns the character
    // count written; the caller wraps in a StringBuilder pattern
    // (mirrors GetClassName / GetWindowText idioms).
    [DllImport("user32.dll", CharSet=CharSet.Unicode)]
    public static extern int GetWindowTextW(IntPtr hWnd, System.Text.StringBuilder lpString, int nMaxCount);

    // Capture-primitive plumbing. GetWindowRect for full-window snapshots;
    // ClientToScreen translates a client-coord trace rect (Get-FieldRect /
    // Get-HeaderRect output) into the screen coords CopyFromScreen needs.
    [DllImport("user32.dll")]
    public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")]
    public static extern bool ClientToScreen(IntPtr h, ref POINT p);

    // SendInput + foreground verification ─────────────
    // Synthetic-keyboard-input plumbing for modifier-key combos that
    // PostMessage can't deliver (PostMessage doesn't update the
    // GetKeyState table that main.cpp:4097's Ctrl+Shift+D handler reads
    // via GetKeyState(VK_CONTROL) & 0x8000). SendInput goes through the
    // hardware-input path and DOES update GetKeyState. Hazards:
    //   1. SendInput delivers to whatever window is FOREGROUND, not to
    //      a specific HWND target. Send-KeyCombo verifies foreground
    //      before any inject (INFRA-exit if foreground can't be
    //      acquired) so Ctrl+Shift+D never sprays into arbitrary apps.
    //   2. Mid-combo death (throw, ctrl+C) between modifier-down and
    //      modifier-up leaves Ctrl/Shift stuck for the next foreground
    //      app. Send-KeyCombo wraps the down/up sequence in try/finally
    //      so modifier-up always fires.
    [DllImport("user32.dll")]
    public static extern uint SendInput(uint nInputs, INPUT[] pInputs, int cbSize);
    [DllImport("user32.dll")]
    public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")]
    public static extern bool IsWindowEnabled(IntPtr h);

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
$script:WM_APP_TEST_DOCK  = 0x8003   # WM_APP + 3 (dock-open dispatch)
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
# modifier keys + dock keybind primary. Used by Send-KeyCombo for Ctrl+Shift+D dispatch
# (PostMessage can't deliver — see SmokeP doc-comment).
$script:VK_SHIFT       = 0x10
$script:VK_CONTROL     = 0x11
$script:VK_D           = 0x44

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
$Global:VK_D           = $script:VK_D

function MakeLParam([int]$x, [int]$y) {
    return [IntPtr](($y -shl 16) -bor ($x -band 0xFFFF))
}

function Boot-Editor {
    param(
        [Parameter(Mandatory=$true)][string]$ProfileName,
        [Parameter(Mandatory=$true)][string]$TracePath,
        [int]$WindowW = 1920,
        [int]$WindowH = 600
    )
    $here = $PSScriptRoot
    $exe  = (Resolve-Path (Join-Path $here "..\build\glazeline.exe")).Path
    $settingsPath = Join-Path $here "fixtures\data\settings.json"
    $settingsPath = [System.IO.Path]::GetFullPath($settingsPath)

    # ── Target-monitor resolution (PART 1a, ────────────────
    # GLAZELINE_TEST_MONITOR=N selects display N (1-indexed; matches Windows Settings UI
    # convention). Unset → primary. The target's WorkingArea becomes the anchor for the
    # editor's startup position and is exported in the returned $ctx so scenarios can
    # derive geometry from it (dock_persistence's distinct-pos test, future
    # maximize-against-work-area assertions, etc.). Primary-monitor geometry assumptions in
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

    $proc = Start-Process -FilePath $exe -PassThru
    # Poll for the window. Editor boot includes config parse + first
    # compile + first render -- usually well under 1s but be generous on
    # cold runs. Use [NullString]::Value (not $null) for the window-name
    # parameter -- PowerShell marshals $null to "" which makes FindWindow
    # search for windows with empty titles instead of any-title.
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 80; ++$i) {
        Start-Sleep -Milliseconds 100
        $hwnd = [SmokeP]::FindWindowW("GlazelineTicker", [NullString]::Value)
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
    [SmokeP]::SetForegroundWindow($hwnd) | Out-Null
    # Settle: post-MoveWindow recompile + at least one render frame so
    # field-rect emits are in the trace before any Get-FieldRect lookup.
    Start-Sleep -Milliseconds 700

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
        Start-Sleep -Milliseconds 200
    }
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

function Click-At {
    param([IntPtr]$Hwnd, [int]$X, [int]$Y)
    $lp = MakeLParam $X $Y
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONDOWN, [IntPtr]$script:MK_LBUTTON, $lp) | Out-Null
    Start-Sleep -Milliseconds 60
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONUP, [IntPtr]0, $lp) | Out-Null
    Start-Sleep -Milliseconds 200
}

# ─── PART 1b — WM_APP test-command posters ────────────────────────────
# Replace Send-KeyCombo Ctrl+Z/Y/Ctrl+Shift+D in scenarios. PostMessageW targets MAIN HWND
# (not the dock or focused window) — main.cpp's WndProc owns the WM_APP gate. Dispatch
# self-gates on Editor_InspectorTraceEnabled (= GLAZELINE_INSPECTOR_TRACE env); Boot-Editor
# sets that env every run, so the gate is always open under F42.
#
# Each helper sleeps 200ms post-post to give the editor a frame to render the result before
# the scenario's next assertion.
function Post-TestCommand-Undo {
    param([IntPtr]$Hwnd)
    [SmokeP]::PostMessageW($Hwnd, $script:WM_APP_TEST_UNDO, [IntPtr]0, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 200
}
function Post-TestCommand-Redo {
    param([IntPtr]$Hwnd)
    [SmokeP]::PostMessageW($Hwnd, $script:WM_APP_TEST_REDO, [IntPtr]0, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 200
}
function Post-TestCommand-DockOpen {
    param([IntPtr]$Hwnd)
    [SmokeP]::PostMessageW($Hwnd, $script:WM_APP_TEST_DOCK, [IntPtr]0, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 200
}

function Click-Field {
    param([IntPtr]$Hwnd, [hashtable]$Rect)
    if ($null -eq $Rect) { throw "Click-Field: rect is null (Get-FieldRect found no match)" }
    $cx = $Rect.X + [int]($Rect.W / 2)
    $cy = $Rect.Y + [int]($Rect.H / 2)
    Click-At -Hwnd $Hwnd -X $cx -Y $cy
}

function Press-Key {
    param([IntPtr]$Hwnd, [int]$Vk)
    [SmokeP]::PostMessageW($Hwnd, $script:WM_KEYDOWN, [IntPtr]$Vk, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 30
    [SmokeP]::PostMessageW($Hwnd, $script:WM_KEYUP,   [IntPtr]$Vk, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 80
}

function Type-Text {
    param([IntPtr]$Hwnd, [string]$Text)
    foreach ($ch in $Text.ToCharArray()) {
        [SmokeP]::PostMessageW($Hwnd, $script:WM_CHAR, [IntPtr][int]$ch, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 30
    }
    Start-Sleep -Milliseconds 100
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
    Start-Sleep -Milliseconds 200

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
    Start-Sleep -Milliseconds 200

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

# ── modifier-key combos via SendInput ─────────────────────
#
# Send-KeyCombo delivers a real hardware-input key sequence (modifier down → primary key
# down/up → modifier up) via SendInput. Used for the Ctrl+Shift+D dock keybind at main.cpp,
# whose handler reads GetKeyState(VK_CONTROL/SHIFT) & 0x8000 — a state PostMessage cannot
# update.
#
# HAZARD 1 — FOREGROUND VERIFICATION:
#   SendInput delivers to whatever window is currently FOREGROUND, not
#   to a specific HWND target. If the test machine has another app in
#   the foreground when we inject Ctrl+Shift+D, those modifier-laden
#   shortcuts get sprayed into the other app (Ctrl+Shift+D is bound to
#   "duplicate line" in many IDEs, "bookmark all tabs" in browsers,
#   etc. — silent destruction). This helper REFUSES to inject if it
#   can't confirm GetForegroundWindow == target after a brief retry
#   loop. Caller should treat the throw as INFRA failure (exit 2),
#   distinct from a scenario-logic failure (exit 1).
#
# HAZARD 2 — MODIFIER RELEASE ON DEATH:
#   If the script dies (throw, Ctrl+C, parent kill) between the
#   modifier-down events and the modifier-up events, the OS keeps
#   Ctrl/Shift held down for the NEXT foreground app — a sticky modifier
#   bug that can corrupt typing in whatever runs next. The down/up
#   sequence is wrapped in try/finally so modifier-up always fires,
#   even if the primary key-down/up throws.
function Send-KeyCombo {
    param(
        [Parameter(Mandatory=$true)][IntPtr]$Hwnd,
        [Parameter(Mandatory=$true)][int[]]$Modifiers,   # e.g., @($VK_CONTROL, $VK_SHIFT)
        [Parameter(Mandatory=$true)][int]$Vk             # primary key (e.g., $VK_D)
    )
    # Foreground acquisition with retry. SetForegroundWindow can fail
    # silently on Win10+ (foreground-lock rules, taskbar interactions);
    # the retry loop covers transient blocks. 10 × 50ms = 500ms ceiling.
    [SmokeP]::SetForegroundWindow($Hwnd) | Out-Null
    $fg = [IntPtr]::Zero
    for ($i = 0; $i -lt 10; ++$i) {
        $fg = [SmokeP]::GetForegroundWindow()
        if ($fg -eq $Hwnd) { break }
        Start-Sleep -Milliseconds 50
        [SmokeP]::SetForegroundWindow($Hwnd) | Out-Null
    }
    if ($fg -ne $Hwnd) {
        throw "Send-KeyCombo INFRA: failed to acquire foreground (have $fg, want $Hwnd) — refusing to inject keys"
    }

    # Modifier down → primary down/up → modifier up, with try/finally
    # guaranteeing the up events fire on death. Modifiers released in
    # REVERSE order (LIFO) so the hardware-input log mirrors normal
    # human keypress release patterns.
    $modsDown = @()
    try {
        foreach ($mod in $Modifiers) {
            [SmokeP]::SendKeyEvent([uint16]$mod, $false) | Out-Null
            $modsDown += $mod
            Start-Sleep -Milliseconds 20
        }
        [SmokeP]::SendKeyEvent([uint16]$Vk, $false) | Out-Null
        Start-Sleep -Milliseconds 30
        [SmokeP]::SendKeyEvent([uint16]$Vk, $true)  | Out-Null
    }
    finally {
        for ($i = $modsDown.Length - 1; $i -ge 0; --$i) {
            [SmokeP]::SendKeyEvent([uint16]$modsDown[$i], $true) | Out-Null
            Start-Sleep -Milliseconds 20
        }
    }
    # Post-settle so the WndProc handler completes + any downstream
    # state changes land before the caller probes them.
    Start-Sleep -Milliseconds 200
}

# ── dock-lifecycle polling helpers ────────────────────────
#
# Polling-only async primitives — no fixed sleeps for warp-completion waits.
# FindWindowW("GlazelineDock", null) returns non-null while the dock HWND exists in the
# system window list; null after DockOnClose Complete's DestroyWindow lands. Generous
# timeouts cover both warp directions (warpOpenSec / warpCloseSec = 300ms each +
# first-paint + teardown work).
#
# Wait-DockOpen returns the dock HWND on success, IntPtr.Zero on timeout. Wait-DockClosed
# returns $true on success (HWND vanished within timeout), $false on timeout.

function Wait-DockOpen {
    param(
        [int]$TimeoutMs  = 3000,
        [int]$IntervalMs = 50
    )
    $deadline = (Get-Date).AddMilliseconds($TimeoutMs)
    while ((Get-Date) -lt $deadline) {
        $h = [SmokeP]::FindWindowW("GlazelineDock", [NullString]::Value)
        if ($h -ne [IntPtr]::Zero) { return $h }
        Start-Sleep -Milliseconds $IntervalMs
    }
    return [IntPtr]::Zero
}

function Wait-DockClosed {
    param(
        [int]$TimeoutMs  = 3000,
        [int]$IntervalMs = 50
    )
    $deadline = (Get-Date).AddMilliseconds($TimeoutMs)
    while ((Get-Date) -lt $deadline) {
        $h = [SmokeP]::FindWindowW("GlazelineDock", [NullString]::Value)
        if ($h -eq [IntPtr]::Zero) { return $true }
        Start-Sleep -Milliseconds $IntervalMs
    }
    return $false
}

# ── dock-content provable-hit primitives ────────────────
#
# Get-DockTitle reads the dock's window title (the provable-hit signal for content-edit
# scenarios; descriptor.title = L"Edit content — " + zoneId, so a title that contains the
# expected zone-id fragment proves the dblclk reached AttachToDock + Open).
#
# Discover-CanvasLeaf finds the client-space (x, y) that selects a named leaf zone on the
# canvas. The canvas viewport transform (scale + centerOrigin) varies per profile + window
# dims, so the c3 scenarios can't hardcode click coords; instead they spray a candidate
# grid through Click-At and parse the inspector trace for the most recent ZoneId field-rect
# bearing the target zone name — that signals which click selected the leaf. The same coord
# then doubles as the dblclk target (the renamed-zone path in dock_rename_dblclk's v6
# lineage proved this works deterministically across the rename mutation).
#
# CandidateGrid: y-band sweeps the typical canvas y-range first (Profile 3 ticker is a thin
# row at client y≈80-119), then x sweeps left-to-right covering the row. Caller can
# override both lists; default covers Profile 3's "main" zone with ample margin. Returns
# @{X; Y} on hit, $null on miss.

function Get-DockTitle {
    param([IntPtr]$Hwnd)
    $sb = New-Object System.Text.StringBuilder 512
    [SmokeP]::GetWindowTextW($Hwnd, $sb, 512) | Out-Null
    return $sb.ToString()
}

function Discover-CanvasLeaf {
    param(
        [Parameter(Mandatory=$true)] [IntPtr]$MainHwnd,
        [Parameter(Mandatory=$true)] [string]$TracePath,
        [Parameter(Mandatory=$true)] [string]$ZoneName,
        [int[]]$YBand = @(95, 90, 100, 85, 105, 110),
        [int[]]$XBand = @(500, 700, 400, 600, 800, 350, 850, 1000, 1200)
    )
    foreach ($y in $YBand) {
        foreach ($x in $XBand) {
            Click-At -Hwnd $MainHwnd -X $x -Y $y
            Start-Sleep -Milliseconds 200
            $rect = Get-FieldRect -TracePath $TracePath -FieldId "ZoneId" -Zone $ZoneName
            if ($null -ne $rect) {
                return @{ X = $x; Y = $y }
            }
        }
    }
    return $null
}

# Dblclk via the LBDOWN-LBUP-LBDBLCLK-LBUP PostMessage sequence the v6 harness validated.
# CS_DBLCLKS is set on the editor's window class (main.cpp), so WM_LBUTTONDBLCLK reaches
# WndProc unmodified. Returns nothing — caller polls via Wait-DockOpen + Get-DockTitle for
# the provable-hit assertion.
function DblClick-At {
    param([IntPtr]$Hwnd, [int]$X, [int]$Y)
    $WM_LBUTTONDBLCLK = 0x0203
    $lp = MakeLParam $X $Y
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONDOWN,
        [IntPtr]$script:MK_LBUTTON, $lp) | Out-Null
    Start-Sleep -Milliseconds 30
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONUP,
        [IntPtr]0, $lp) | Out-Null
    Start-Sleep -Milliseconds 30
    [SmokeP]::PostMessageW($Hwnd, $WM_LBUTTONDBLCLK,
        [IntPtr]$script:MK_LBUTTON, $lp) | Out-Null
    Start-Sleep -Milliseconds 50
    [SmokeP]::PostMessageW($Hwnd, $script:WM_LBUTTONUP,
        [IntPtr]0, $lp) | Out-Null
}
