# ──────────────────────────────────────────────────────────────────────
# Labels adds name tags only: turning it on changes no pixel of the brand or the clock.
#
# The Labels toggle used to tint every container's padding ring, and the strip's root ring is
# the brand and the clock, so both turned olive. Boots "Ticker Brand Clock Fixture"
# (1280 x 48, brand left, clock right) with the real placement and Labels off, grabs the
# brand and clock rects (from the chrome-rect trace), turns Labels on (toolbar command 4),
# grabs them again, turns it off and grabs a third time.
#   L1 — the strip-size trace reports Labels on after the toggle, off after the second.
#   L2 — with Labels on, every pixel of the brand and clock rects matches the Labels-off
#        grab, except pixels that also changed between the two Labels-off grabs (the clock
#        text when the minute turns). That box is at most MAX_MASK_FRACTION of the rects.
# PNGs go to tests\_runs\labels_no_tint\. Never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "labels_no_tint"
$runDir    = Join-Path $PSScriptRoot "_runs\$scenarioName"
$tracePath = Join-Path $runDir "trace.log"
New-Item -ItemType Directory -Force $runDir | Out-Null
$results = @()

$WM_COMMAND        = 0x0111
$CMD_TOGGLE_LABELS = 4
# The editor keeps drawing the whole window for 2 s after a message (kEditorSettleSec); a
# grab after that sees the strip-only frames too.
$SETTLE_MS         = 2500
$MAX_MASK_FRACTION = 0.25

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

# The pixels (ARGB ints) of a client rect, read from the screen; also saved as a PNG.
function Grab([IntPtr]$hwnd, $r, [string]$png) {
    $pt = New-Object SmokeP+POINT
    $pt.X = $r.X; $pt.Y = $r.Y
    [SmokeP]::ClientToScreen($hwnd, [ref]$pt) | Out-Null
    $bmp = New-Object System.Drawing.Bitmap $r.W, $r.H
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    try {
        $g.CopyFromScreen($pt.X, $pt.Y, 0, 0, [System.Drawing.Size]::new($r.W, $r.H))
        $bmp.Save($png, [System.Drawing.Imaging.ImageFormat]::Png)
        $rect = [System.Drawing.Rectangle]::new(0, 0, $r.W, $r.H)
        $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly,
                              [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
        try {
            $px = New-Object int[] ($r.W * $r.H)
            for ($y = 0; $y -lt $r.H; ++$y) {
                [System.Runtime.InteropServices.Marshal]::Copy(
                    [IntPtr]($data.Scan0.ToInt64() + $y * $data.Stride), $px, $y * $r.W, $r.W)
            }
            return ,$px
        } finally { $bmp.UnlockBits($data) }
    } finally { $g.Dispose(); $bmp.Dispose() }
}

$ctx = Boot-Editor -ProfileName "Ticker Brand Clock Fixture" -TracePath $tracePath `
                   -WindowW 1920 -WindowH 600 -AutoFit -NoOverlay
try {
    Start-Sleep -Milliseconds $SETTLE_MS   # time: whole-window frames stop 2 s after the last message
    $lay0 = Get-StripLayout -TracePath $tracePath
    if (-not $lay0.Brand -or -not $lay0.Clock) { throw "no brand or clock rect in the trace" }
    $rects = @{ brand = $lay0.Brand; clock = $lay0.Clock }

    $off = @{}; $on = @{}; $off2 = @{}
    foreach ($k in $rects.Keys) { $off[$k] = Grab $ctx.Hwnd $rects[$k] (Join-Path $runDir "$k.off.png") }

    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_TOGGLE_LABELS, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds $SETTLE_MS   # time: whole-window frames stop 2 s after the last message
    $lay1 = Get-StripLayout -TracePath $tracePath
    foreach ($k in $rects.Keys) { $on[$k] = Grab $ctx.Hwnd $rects[$k] (Join-Path $runDir "$k.on.png") }

    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_TOGGLE_LABELS, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds $SETTLE_MS   # time: whole-window frames stop 2 s after the last message
    $lay2 = Get-StripLayout -TracePath $tracePath
    foreach ($k in $rects.Keys) { $off2[$k] = Grab $ctx.Hwnd $rects[$k] (Join-Path $runDir "$k.off2.png") }

    $results += Report (($lay0.Overlay -eq 0) -and ($lay1.Overlay -eq 1) -and ($lay2.Overlay -eq 0)) `
        ("L1: Labels off -> on -> off: overlay={0},{1},{2}" -f $lay0.Overlay, $lay1.Overlay, $lay2.Overlay)

    foreach ($k in @("brand", "clock")) {
        $a = $off[$k]; $b = $on[$k]; $c = $off2[$k]
        $masked = 0; $diff = 0; $first = $null
        for ($i = 0; $i -lt $a.Length; ++$i) {
            if ($a[$i] -ne $c[$i]) { ++$masked; continue }
            if ($a[$i] -ne $b[$i]) {
                ++$diff
                if ($null -eq $first) {
                    $first = "x={0} y={1} off=#{2:X8} on=#{3:X8}" -f ($i % $rects[$k].W), [int][Math]::Floor($i / $rects[$k].W), $a[$i], $b[$i]
                }
            }
        }
        $frac = $masked / [double]$a.Length
        $results += Report (($diff -eq 0) -and ($frac -le $MAX_MASK_FRACTION)) `
            ("L2 {0}: {1} px changed with Labels on (first: {2}); {3:P1} left out as moving" -f `
                $k, $diff, $(if ($first) { $first } else { "none" }), $frac)
    }
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
