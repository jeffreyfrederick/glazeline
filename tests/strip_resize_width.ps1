# ──────────────────────────────────────────────────────────────────────
# Strip handles: the right edge of the selected strip writes container_width.
#
# Profile 1 (800 x 74). The strip (the root) is selected with ']' (first rect).
#   V1 — Click on the right-edge handle without moving: nothing is stored.
#   V2 — Drag it 60 screen px right: container_width is stored, larger than 800, by the
#        pointer travel in canvas px (the canvas may be scaled to fit).
#   V3 — One Undo restores the old width and stored value.
#   V4 — Dragging far left stops where the strip's items fit (at least 24 px): the same
#        floor a typed value has (the Size card, size_strip). After Undo, typing 1 into
#        the Size card stores the same value.
#   V0 — (first) With the right edge held 40 px out, the size readout shows the strip's
#        live width × height, and its tag sits clear of the strip. Moving back to the start
#        before letting go stores nothing.
#
# Reads the zone-rect, strip-size and drag-size test traces; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")
. (Join-Path $PSScriptRoot "_size_helpers.ps1")

$scenarioName = "strip_resize_width"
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
    $scale = $r0.W / [double]$s0.W
    $hx = $r0.X + $r0.W; $hy = $r0.Y + [int]($r0.H / 2)

    # V0
    $holdPx = 40
    $mark = Get-TraceMark $tracePath
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_LBUTTONDOWN, [IntPtr]$MK_LBUTTON, (MakeLParam $hx $hy)) | Out-Null
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]$MK_LBUTTON, (MakeLParam ($hx + $holdPx) $hy)) | Out-Null
    $wantW = [Math]::Round($s0.W + $holdPx / $scale)
    $m = Wait-DragSize $mark { param($w, $h) $w -ne $s0.W }
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]$MK_LBUTTON, (MakeLParam $hx $hy)) | Out-Null
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_LBUTTONUP, [IntPtr]0, (MakeLParam $hx $hy)) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $ok = $false; $desc = "no drag-size line"
    if ($m) {
        $textW = [int]$m[1]; $textH = [int]$m[2]
        $tx = [int]$m[3]; $ty = [int]$m[4]; $tW = [int]$m[5]; $tH = [int]$m[6]
        $bx = [int]$m[7]; $by = [int]$m[8]; $bW = [int]$m[9]; $bH = [int]$m[10]
        $clear = ($tx + $tW -le $bx) -or ($bx + $bW -le $tx) -or ($ty + $tH -le $by) -or ($by + $bH -le $ty)
        $ok = ([Math]::Abs($textW - $wantW) -le 2) -and ($textH -eq $s0.H) -and $clear -and ([Math]::Abs($bx - $r0.X) -le 1) -and ([Math]::Abs($by - $r0.Y) -le 1)
        $desc = "text {0} x {1} (want ~{2} x {3}); tag {4},{5} {6}x{7}; strip {8},{9} {10}x{11}; clear={12}" -f `
            $textW, $textH, $wantW, $s0.H, $tx, $ty, $tW, $tH, $bx, $by, $bW, $bH, $clear
    }
    $sv0 = Get-Strip
    $results += Report ($ok -and ($sv0.SW -eq $s0.SW)) ("V0: right edge held +{0} px: {1}; stored_w after {2}" -f $holdPx, $desc, $sv0.SW)

    # V1
    Click-At -Hwnd $ctx.Hwnd -X $hx -Y $hy
    Sync-Editor -Hwnd $ctx.Hwnd
    $s1 = Get-Strip
    $results += Report (($s0.Sel -eq 1) -and ($s1.SW -eq $s0.SW) -and ($s1.W -eq $s0.W)) `
        ("V1: root selected={0}; click on the handle: stored_w {1} -> {2}" -f $s0.Sel, $s0.SW, $s1.SW)

    # V2
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $hx -Y0 $hy -X1 ($hx + 60) -Y1 $hy
    $s2 = Get-Strip
    $want = $s0.W + 60 / $scale
    $results += Report (($s2.SW -gt $s0.W) -and ([Math]::Abs($s2.W - $want) -le 2) -and ($s2.Sel -eq 1)) `
        ("V2: drag +60 px: width {0} (want ~{1:N0}), stored_w {2}, still selected {3}" -f $s2.W, $want, $s2.SW, $s2.Sel)

    # V3
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $s3 = Get-Strip
    $results += Report (($s3.W -eq $s0.W) -and ($s3.SW -eq $s0.SW)) ("V3: Undo: width {0}, stored_w {1}" -f $s3.W, $s3.SW)

    # V4
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]$VK_OEM_6, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    if ((Get-Strip).Sel -ne 1) {   # the undo may have cleared the selection: ']' from none picks the root
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]0xDC, [IntPtr]0) | Out-Null   # '\' clears
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]$VK_OEM_6, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
    }
    $r4 = Get-Root
    $hx = $r4.X + $r4.W; $hy = $r4.Y + [int]($r4.H / 2)
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $hx -Y0 $hy -X1 ($r4.X - 400) -Y1 $hy
    $s4 = Get-Strip
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    if ((Get-Strip).Sel -ne 1) {
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]0xDC, [IntPtr]0) | Out-Null
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_KEYDOWN, [IntPtr]$VK_OEM_6, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
    }
    $script:tracePath = $tracePath; $script:ctx = $ctx
    if ($s0.SW -eq 0) { Click-Kind "WidthKind" "Fixed" }   # a Fill width has no number to type
    Type-Size "SizeW" "1"
    $s5 = Get-Strip
    $results += Report (($s4.SW -ge 24) -and ($s4.SW -eq $s5.SW)) `
        ("V4: drag far left: stored_w {0}; typed 1: {1}" -f $s4.SW, $s5.SW)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
