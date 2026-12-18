# ──────────────────────────────────────────────────────────────────────
# "Space" on the canvas and in the Size card (format 2 step 6, pictures 27 and 21).
#
# Ticker with Alerts, with alerts given a 24 px margin on its left (a copy of assets):
#   V1 — Gaps on (the editor's default), nothing selected: the band shows.
#   V2 — Gaps off, nothing selected or hovered: the band is hidden.
#   V3 — Gaps off, alerts selected: the band shows.
#   V4 — Gaps off, alerts hovered (not selected): the band shows; pointer away: hidden.
#   V5 — Click the band: the popover opens, "Space: left 24 px"; Esc closes it.
#   V6 — Click the band, then Clear: the margin goes, alerts' right edge stays, its left edge
#        comes back to where the band began.
#   V7 — One Undo brings the margin back.
#   V8 — The Size card's Space row shows "left 24 px" and its Clear clears it the same way.
#   V9 — One Undo brings it back again.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "space_before"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$CMD_GAPS = 11     # View > Gaps
$MARGIN   = 24     # the margin the test gives alerts (canvas px)
$TOL      = 1
$BAND_WAIT_MS = 2000   # the frame after an input has drawn (one frame is ~16 ms)
$QUIET_WAIT_MS = 6000  # the editor went quiet: 2 s after the last message, plus a tick

$data = New-AssetsCopy -Name $scenarioName
$path = Profile-Path $data "Ticker with Alerts"
$json = Get-Content $path -Raw | ConvertFrom-Json
$json.strip.items[0] | Add-Member -NotePropertyName margin -NotePropertyValue ([pscustomobject]@{ left = $MARGIN })
[IO.File]::WriteAllText($path, ($json | ConvertTo-Json -Depth 20), (New-Object System.Text.UTF8Encoding $false))

function Band {
    $l = Last-Line 'margin-band (none|item="alerts")'
    if ($l -match 'margin-band item="alerts" side=(\w+) px=([\d.]+) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) shown=(\d) hover=(\d)') {
        return [pscustomobject]@{ Side = $Matches[1]; Px = [double]$Matches[2]; X = [int]$Matches[3]; Y = [int]$Matches[4]
                                  W = [int]$Matches[5]; H = [int]$Matches[6]; Shown = [int]$Matches[7]; Hover = [int]$Matches[8] }
    }
    return [pscustomobject]@{ Side = ""; Px = 0; X = 0; Y = 0; W = 0; H = 0; Shown = 0; Hover = 0 }
}
# The band once the frame after an input has drawn it: waits (up to BAND_WAIT_MS) for its
# line with the expected state; a state that did not change writes no line, so it then reads
# the newest one.
function Band-After([long]$mark, [int]$shown) {
    $null = Wait-Trace -TracePath $script:tracePath -Pattern "margin-band item=`"alerts`" .* shown=$shown" -Since $mark -TimeoutMs $BAND_WAIT_MS -NoThrow
    return Band
}
function Alerts {
    $l = Last-Line 'zone-rect idx=\d+ zone="alerts"'
    $null = $l -match 'x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) .*mg=([\d.]+),([\d.]+),([\d.]+),([\d.]+)'
    return [pscustomobject]@{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4]
                              MgLeft = [double]$Matches[5] }
}
function Last-SizeCardSpace {
    $l = Last-Line 'size-card .* space="([^"]*)"'
    if ($l -and $l -match 'space="([^"]*)"') { return $Matches[1] }
    return ""
}
# A hover needs the real pointer over the window: a posted move alone is followed at once by
# WM_MOUSELEAVE, which clears it. Moves the real pointer to a client point (put back after).
Add-Type -Namespace SpaceTest -Name Cursor -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
[System.Runtime.InteropServices.DllImport("user32.dll")] public static extern bool GetCursorPos(out long p);
'@
function Hover-At([int]$x, [int]$y) {
    $pt = New-Object SmokeP+POINT
    $pt.X = $x; $pt.Y = $y
    [SmokeP]::ClientToScreen($ctx.Hwnd, [ref]$pt) | Out-Null
    [SpaceTest.Cursor]::SetCursorPos($pt.X, $pt.Y) | Out-Null
    Move-Pointer $x $y
}
function Move-Pointer([int]$x, [int]$y) {
    [SmokeP]::PostMessageW($ctx.Hwnd, 0x0200, [IntPtr]0, (MakeLParam $x $y)) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}

[long]$packed = 0
[SpaceTest.Cursor]::GetCursorPos([ref]$packed) | Out-Null
$pb = [BitConverter]::GetBytes($packed)
$savedCursor = @{ X = [BitConverter]::ToInt32($pb, 0); Y = [BitConverter]::ToInt32($pb, 4) }
$ctx = Boot-Shipped "Ticker with Alerts" $data
try {
    $a0 = Alerts
    $away = @(($a0.X + 40), ($a0.Y + $a0.H + 200))     # empty canvas under the strip

    # V1
    Move-Pointer $away[0] $away[1]
    $b = Band
    $results += Report (($b.Shown -eq 1) -and ($b.Side -eq "left") -and ($b.Px -eq $MARGIN)) `
        ("V1: Gaps on: band shown={0} side={1} px={2}" -f $b.Shown, $b.Side, $b.Px)

    # V2
    Post-Command $CMD_GAPS
    $b = Band
    $results += Report ($b.Shown -eq 0) ("V2: Gaps off, nothing selected: shown={0}" -f $b.Shown)

    # V3
    Click-At -Hwnd $ctx.Hwnd -X ($a0.X + [int]($a0.W / 2)) -Y ($a0.Y + [int]($a0.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $b = Band
    $results += Report ($b.Shown -eq 1) ("V3: alerts selected: shown={0}" -f $b.Shown)

    # V4
    $m = Get-TraceMark -TracePath $script:tracePath
    Press-Key -Hwnd $ctx.Hwnd -Vk 0x1B      # Esc clears the selection
    Move-Pointer $away[0] $away[1]
    $hidden = (Band-After $m 0).Shown
    # The view changes with the selection (the inspector closes): once it is quiet, alerts'
    # rect is where it is drawn.
    $null = Wait-Trace -TracePath $script:tracePath -Pattern '^\[editor\] input animation done$' -Since $m -TimeoutMs $QUIET_WAIT_MS -NoThrow
    $a0 = Alerts
    $m = Get-TraceMark -TracePath $script:tracePath
    Hover-At ($a0.X + [int]($a0.W / 2)) ($a0.Y + [int]($a0.H / 2))
    $null = Wait-Trace -TracePath $script:tracePath -Pattern '^\[editor\] glow done which=hover t=1$' -Since $m -TimeoutMs 3000 -NoThrow
    $hovered = (Band-After $m 1).Shown
    $m = Get-TraceMark -TracePath $script:tracePath
    Hover-At $away[0] $away[1]
    $after = (Band-After $m 0).Shown
    [SpaceTest.Cursor]::SetCursorPos($savedCursor.X, $savedCursor.Y) | Out-Null
    $results += Report (($hidden -eq 0) -and ($hovered -eq 1) -and ($after -eq 0)) `
        ("V4: not selected {0}, hovered {1}, pointer away {2}" -f $hidden, $hovered, $after)

    # V5
    Click-At -Hwnd $ctx.Hwnd -X ($a0.X + [int]($a0.W / 2)) -Y ($a0.Y + [int]($a0.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $null = Wait-Trace -TracePath $script:tracePath -Pattern 'margin-band item="alerts" .* shown=1' -TimeoutMs 3000 -NoThrow
    $b = Band
    $mark = Get-TraceMark -TracePath $script:tracePath
    Move-Pointer ($b.X + [int]($b.W / 2)) ($b.Y + [int]($b.H / 2))
    Click-At -Hwnd $ctx.Hwnd -X ($b.X + [int]($b.W / 2)) -Y ($b.Y + [int]($b.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $open = Wait-Trace -TracePath $script:tracePath -Pattern 'margin-pop-open item="alerts" side=left px=24' -Since $mark -TimeoutMs 3000 -NoThrow
    $words = Wait-Trace -TracePath $script:tracePath -Pattern 'margin-pop item="alerts" side=left px=24 .* text="Space: left 24 px"' -Since $mark -TimeoutMs 3000 -NoThrow
    Press-Key -Hwnd $ctx.Hwnd -Vk 0x1B
    Sync-Editor -Hwnd $ctx.Hwnd
    $closed = Wait-Trace -TracePath $script:tracePath -Pattern 'margin-pop-close' -Since $mark -TimeoutMs 3000 -NoThrow
    $results += Report ([bool]$open -and [bool]$words -and [bool]$closed) ("V5: popover opened {0}, says 'Space: left 24 px' {1}, Esc closed it {2}" -f [bool]$open, [bool]$words, [bool]$closed)

    # V6
    $a1 = Alerts
    $mark = Get-TraceMark -TracePath $script:tracePath
    Click-At -Hwnd $ctx.Hwnd -X ($b.X + [int]($b.W / 2)) -Y ($b.Y + [int]($b.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $open = Wait-Trace -TracePath $script:tracePath -Pattern 'margin-pop-open item="alerts"' -Since $mark -TimeoutMs 3000 -NoThrow
    # The popover's line is written when it changes: the newest one, as it opened before.
    $null = Wait-Trace -TracePath $script:tracePath -Pattern 'margin-pop item="alerts"' -TimeoutMs 3000 -NoThrow
    $pop = Last-Line 'margin-pop item="alerts" side=left px=24 clear_x=(-?\d+) clear_y=(-?\d+) clear_w=(\d+) clear_h=(\d+)'
    $cleared = $null
    if ($open -and $pop -and $pop -match 'clear_x=(-?\d+) clear_y=(-?\d+) clear_w=(\d+) clear_h=(\d+)') {
        Click-At -Hwnd $ctx.Hwnd -X ([int]$Matches[1] + [int]([int]$Matches[3] / 2)) -Y ([int]$Matches[2] + [int]([int]$Matches[4] / 2))
        Sync-Editor -Hwnd $ctx.Hwnd
        $cleared = Wait-Trace -TracePath $script:tracePath -Pattern 'margin-clear item="alerts" sides=left' -Since $mark -TimeoutMs 3000 -NoThrow
    }
    $a2 = Alerts
    $rightKept = [Math]::Abs(($a2.X + $a2.W) - ($a1.X + $a1.W)) -le $TOL
    $leftBack  = [Math]::Abs($a2.X - $b.X) -le $TOL
    $results += Report ([bool]$cleared -and ($a2.MgLeft -eq 0) -and $rightKept -and $leftBack) `
        ("V6: Clear on the canvas: margin {0}, left {1} -> {2} (band at {3}), right {4} -> {5}" -f `
            $a2.MgLeft, $a1.X, $a2.X, $b.X, ($a1.X + $a1.W), ($a2.X + $a2.W))

    # V7
    Post-Command $CMD_UNDO
    $a3 = Alerts
    $results += Report (($a3.MgLeft -eq $MARGIN) -and ($a3.X -eq $a1.X) -and ($a3.W -eq $a1.W)) `
        ("V7: Undo: margin {0}, x {1}, w {2}" -f $a3.MgLeft, $a3.X, $a3.W)

    # V8
    Press-Key -Hwnd $ctx.Hwnd -Vk 0x1B
    $m = Get-TraceMark -TracePath $script:tracePath
    Click-At -Hwnd $ctx.Hwnd -X ($a3.X + [int]($a3.W / 2)) -Y ($a3.Y + [int]($a3.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    # The card is drawn in the frame after the click (its lines are written when they change,
    # so the card's may be from before): wait for its Clear.
    $null = Wait-Trace -TracePath $script:tracePath -Pattern 'inspector-button label="Clear space"' -TimeoutMs 3000 -NoThrow
    $card = Last-SizeCardSpace
    $btn = Last-Line 'inspector-button label="Clear space" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $cleared = $null
    $mark = Get-TraceMark -TracePath $script:tracePath
    if ($btn -and $btn -match 'x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') {
        Click-At -Hwnd $ctx.Hwnd -X ([int]$Matches[1] + [int]([int]$Matches[3] / 2)) -Y ([int]$Matches[2] + [int]([int]$Matches[4] / 2))
        Sync-Editor -Hwnd $ctx.Hwnd
        $cleared = Wait-Trace -TracePath $script:tracePath -Pattern 'margin-clear item="alerts" sides=left' -Since $mark -TimeoutMs 3000 -NoThrow
    }
    $a4 = Alerts
    $results += Report (($card -eq "left 24 px") -and [bool]$cleared -and ($a4.MgLeft -eq 0) -and
                        ([Math]::Abs(($a4.X + $a4.W) - ($a3.X + $a3.W)) -le $TOL)) `
        ("V8: Size card row '{0}', Clear: margin {1}, right {2} -> {3}" -f $card, $a4.MgLeft, ($a3.X + $a3.W), ($a4.X + $a4.W))

    # V9
    Post-Command $CMD_UNDO
    $a5 = Alerts
    $results += Report ($a5.MgLeft -eq $MARGIN) ("V9: Undo: margin {0}" -f $a5.MgLeft)
}
finally {
    [SpaceTest.Cursor]::SetCursorPos($savedCursor.X, $savedCursor.Y) | Out-Null
    Stop-Editor -Ctx $ctx
}

$passes = @($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
