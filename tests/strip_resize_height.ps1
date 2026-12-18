# ──────────────────────────────────────────────────────────────────────
# Strip handles: the bottom edge of the selected strip writes container_height.
#
# Profile 1 (800 x 74). The strip (the root) is selected with ']' (first rect).
#   V1 — Click on the bottom-edge handle without moving: nothing is stored.
#   V2 — Drag it 30 screen px down: container_height is stored, larger than 74, by the
#        pointer travel in canvas px (the canvas may be scaled to fit).
#   V3 — One Undo restores the old height and stored value.
#   V4 — Dragging far up stops where the strip's items fit (at least 24 px): the same
#        floor a typed value has (the Size card, size_strip). After Undo, typing 1 into
#        the Size card stores the same value.
#   V0 — (first) With the bottom edge held 20 px out, the size readout shows the strip's
#        live width × height, and its tag sits clear of the strip. Moving back to the start
#        before letting go stores nothing.
#
# Reads the zone-rect, strip-size and drag-size test traces; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")
. (Join-Path $PSScriptRoot "_size_helpers.ps1")

$scenarioName = "strip_resize_height"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$WM_COMMAND = 0x0111; $CMD_UNDO = 12
$WM_KEYDOWN = 0x0100; $VK_OEM_6 = 0xDD

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-Strip {
    $m = Select-String -Path $tracePath -Pattern 'strip-size w=(\d+) h=(\d+) stored_w=(\d+) stored_h=(\d+) root_selected=(\d)' |
         Select-Object -Last 1
    $g = $m.Matches[0].Groups
    return [pscustomobject]@{ W = [int]$g[1].Value; H = [int]$g[2].Value; SW = [int]$g[3].Value
                              SH = [int]$g[4].Value; Sel = [int]$g[5].Value }
}
function Get-Root {
    $m = Select-String -Path $tracePath -Pattern 'zone-rect idx=0 zone="" parent=-1 .* x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)' |
         Select-Object -Last 1
    $g = $m.Matches[0].Groups
    return [pscustomobject]@{ X = [int]$g[1].Value; Y = [int]$g[2].Value; W = [int]$g[3].Value; H = [int]$g[4].Value }
}

# The newest size readout line written after $since whose text passes $accept (w, h), as
# its 10 groups (text w, text h, tag x y w h, box x y w h); $null if none comes.
function Wait-DragSize([long]$since, [scriptblock]$accept) {
    $pat = 'drag-size text="(\d+) \S+ (\d+)" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) box_x=(-?\d+) box_y=(-?\d+) box_w=(\d+) box_h=(\d+)'
    $script:dragSize = $null
    $null = Wait-Until -NoThrow -What "drag-size line" {
        foreach ($l in (Read-TraceSince $tracePath $since)) {
            if ($l -match $pat -and (& $accept ([int]$Matches[1]) ([int]$Matches[2]))) { $script:dragSize = $Matches.Clone() }
        }
        return ($null -ne $script:dragSize)
    }
    return $script:dragSize
}

$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]$VK_OEM_6, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $s0 = Get-Strip; $r0 = Get-Root
    $scale = $r0.H / [double]$s0.H
    $hx = $r0.X + [int]($r0.W / 2); $hy = $r0.Y + $r0.H

    # V0
    $holdPx = 20
    $mark = Get-TraceMark $tracePath
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_LBUTTONDOWN, [IntPtr]$MK_LBUTTON, (MakeLParam $hx $hy)) | Out-Null
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]$MK_LBUTTON, (MakeLParam $hx ($hy + $holdPx))) | Out-Null
    $wantH = [Math]::Round($s0.H + $holdPx / $scale)
    $m = Wait-DragSize $mark { param($w, $h) $h -ne $s0.H }
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]$MK_LBUTTON, (MakeLParam $hx $hy)) | Out-Null
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_LBUTTONUP, [IntPtr]0, (MakeLParam $hx $hy)) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $ok = $false; $desc = "no drag-size line"
    if ($m) {
        $textW = [int]$m[1]; $textH = [int]$m[2]
        $tx = [int]$m[3]; $ty = [int]$m[4]; $tW = [int]$m[5]; $tH = [int]$m[6]
        $bx = [int]$m[7]; $by = [int]$m[8]; $bW = [int]$m[9]; $bH = [int]$m[10]
        $clear = ($tx + $tW -le $bx) -or ($bx + $bW -le $tx) -or ($ty + $tH -le $by) -or ($by + $bH -le $ty)
        $ok = ($textW -eq $s0.W) -and ([Math]::Abs($textH - $wantH) -le 2) -and $clear -and ([Math]::Abs($bx - $r0.X) -le 1) -and ([Math]::Abs($by - $r0.Y) -le 1)
        $desc = "text {0} x {1} (want {2} x ~{3}); tag {4},{5} {6}x{7}; strip {8},{9} {10}x{11}; clear={12}" -f `
            $textW, $textH, $s0.W, $wantH, $tx, $ty, $tW, $tH, $bx, $by, $bW, $bH, $clear
    }
    $sv0 = Get-Strip
    $results += Report ($ok -and ($sv0.SH -eq $s0.SH)) ("V0: bottom edge held +{0} px: {1}; stored_h after {2}" -f $holdPx, $desc, $sv0.SH)

    # V1
    Click-At -Hwnd $ctx.Hwnd -X $hx -Y $hy
    Sync-Editor -Hwnd $ctx.Hwnd
    $s1 = Get-Strip
    $results += Report (($s0.Sel -eq 1) -and ($s1.SH -eq $s0.SH) -and ($s1.H -eq $s0.H)) `
        ("V1: root selected={0}; click on the handle: stored_h {1} -> {2}" -f $s0.Sel, $s0.SH, $s1.SH)

    # V2
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $hx -Y0 $hy -X1 $hx -Y1 ($hy + 30)
    $s2 = Get-Strip
    $want = $s0.H + 30 / $scale
    $results += Report (($s2.SH -gt $s0.H) -and ([Math]::Abs($s2.H - $want) -le 2) -and ($s2.Sel -eq 1)) `
        ("V2: drag +30 px: height {0} (want ~{1:N0}), stored_h {2}, still selected {3}" -f $s2.H, $want, $s2.SH, $s2.Sel)

    # V3
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $s3 = Get-Strip
    $results += Report (($s3.H -eq $s0.H) -and ($s3.SH -eq $s0.SH)) ("V3: Undo: height {0}, stored_h {1}" -f $s3.H, $s3.SH)

    # V4
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]$VK_OEM_6, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    if ((Get-Strip).Sel -ne 1) {   # the undo may have cleared the selection: ']' from none picks the root
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]0xDC, [IntPtr]0) | Out-Null   # '\' clears
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]$VK_OEM_6, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
    }
    $r4 = Get-Root
    $hx = $r4.X + [int]($r4.W / 2); $hy = $r4.Y + $r4.H
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $hx -Y0 $hy -X1 $hx -Y1 ($r4.Y - 300)
    $s4 = Get-Strip
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    if ((Get-Strip).Sel -ne 1) {
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]0xDC, [IntPtr]0) | Out-Null
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]$VK_OEM_6, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
    }
    $script:tracePath = $tracePath; $script:ctx = $ctx
    Type-Size "SizeH" "1"
    $s5 = Get-Strip
    $results += Report (($s4.SH -ge 24) -and ($s4.SH -eq $s5.SH)) `
        ("V4: drag far up: stored_h {0}; typed 1: {1}" -f $s4.SH, $s5.SH)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
