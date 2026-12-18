# ──────────────────────────────────────────────────────────────────────
# edits_keep_window_size.ps1 -- Edits to the brand, the clock and the logo leave the editor
# window's size alone, even when it is smaller than the editor's minimum; Discard puts the
# strip's height and the canvas back together. Works on a fresh copy of assets.
#
# Ticker (strip 1280 x 48, brand and clock: the editor's minimum width is more than 1600),
# window 1600 x 900, put back to that size before each check:
#   E1 typed brand Width 150: the window stays 1600 x 900; Undo: still, and the width is back
#   E2 Delete the brand, then Add Brand: the window stays; two Undos: still, the brand is back
#   E3 Replace logo... (GLAZELINE_TEST_LOGO_PATH): the window stays; Undo: still, no logo
#   E4 typed clock text Size 22 (the strip's fonts are made again): the window stays; Undo:
#      still, the size is back
#   E5 typed strip Height 60 (the strip's own size: the window may follow), then closing and
#      Discard: the strip's height and the canvas's are both 48 again
# The logo is copied into the real assets/images under a name unique to this run and removed
# at the end.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")
. (Join-Path $PSScriptRoot "_size_helpers.ps1")

$scenarioName = "edits_keep_window_size"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR
$WIN_W = 1600; $WIN_H = 900        # Boot-ShippedSize's window
$STRIP_H = 48                      # Ticker's strip height
$VK_TAB = 0x09
$WM_CLOSE = 0x0010
$EXIT_WAIT_MS = 5000               # the app closes after Discard

# The window's outer size as "W x H".
function Window-Size {
    $r = New-Object SmokeP+RECT
    [SmokeP]::GetWindowRect($script:ctx.Hwnd, [ref]$r) | Out-Null
    return "$($r.Right - $r.Left) x $($r.Bottom - $r.Top)"
}
# Back to 1600 x 900 where it is, so each check starts from the small window.
function Reset-WindowSize {
    $r = New-Object SmokeP+RECT
    [SmokeP]::GetWindowRect($script:ctx.Hwnd, [ref]$r) | Out-Null
    [SmokeP]::MoveWindow($script:ctx.Hwnd, $r.Left, $r.Top, $WIN_W, $WIN_H, $true) | Out-Null
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
function Chrome-Rect([string]$which) {
    $l = Last-Line "chrome-rect which=$which stored=(\d+) selected=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
    if (-not $l -or $l -notmatch "stored=(\d+) selected=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)") { throw "INFRA -- no chrome-rect for $which" }
    return @{ Stored = [int]$Matches[1]; Selected = [int]$Matches[2]; X = [int]$Matches[3]; Y = [int]$Matches[4]
              W = [int]$Matches[5]; H = [int]$Matches[6] }
}
function Select-Widget([string]$which) {
    if ((Chrome-Rect $which).Selected -eq 1) { return }
    $r = Chrome-Rect $which
    Click-At -Hwnd $script:ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $script:ctx.Hwnd
    if ((Chrome-Rect $which).Selected -ne 1) { throw "INFRA -- $which not selected" }
}
function Click-Button([string]$label) {
    $pat = 'inspector-button label="' + [regex]::Escape($label) + '" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $l = Last-Line $pat
    if (-not $l -or $l -notmatch $pat) { throw "INFRA -- no inspector button '$label'" }
    Click-At -Hwnd $script:ctx.Hwnd -X ([int]$Matches[1] + [int]([int]$Matches[3] / 2)) -Y ([int]$Matches[2] + [int]([int]$Matches[4] / 2))
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
function Last-Logo {
    $l = Last-Line 'logo-current path="([^"]*)"'
    if ($l -and $l -match 'logo-current path="([^"]*)"') { return $Matches[1] }
    return ""
}
# The clock's text size from the newest widget-state line.
function Clock-Size {
    $l = Last-Line '\[inspector\] widget-state which=clock .*size=(\d+) '
    if ($l -and $l -match 'size=(\d+) ') { return $Matches[1] }
    return ""
}

# The source logo the hook points Replace logo... at.
$srcDir = Join-Path $PSScriptRoot "_runs\${scenarioName}_src"
if (Test-Path $srcDir) { Remove-Item $srcDir -Recurse -Force }
New-Item -ItemType Directory -Path $srcDir -Force | Out-Null
$logoBase = "gzl-keepwin-test-$PID"
$srcLogo = Join-Path $srcDir "$logoBase.png"
$bmp = New-Object System.Drawing.Bitmap 16, 16
$g = [System.Drawing.Graphics]::FromImage($bmp)
try { $g.Clear([System.Drawing.Color]::FromArgb(255, 200, 30, 40)); $bmp.Save($srcLogo, [System.Drawing.Imaging.ImageFormat]::Png) }
finally { $g.Dispose(); $bmp.Dispose() }
$env:GLAZELINE_TEST_LOGO_PATH = $srcLogo
$imagesDir = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..\assets\images"))
$imagesDirExisted = Test-Path $imagesDir
$logoCopy = Join-Path $imagesDir "$logoBase.png"

try {
    $data = New-AssetsCopy -Name $scenarioName
    $script:ctx = Boot-ShippedSize "Ticker" $data
    try {
        $want = "$WIN_W x $WIN_H"
        $boot = Window-Size
        if ($boot -ne $want) { throw "INFRA -- the window booted at $boot, not $want" }

        # E1
        Select-Widget "brand"
        $w0 = (Chrome-Rect "brand").Stored
        Type-Size "ChromeWidth" "150" "brand"
        $edited = Window-Size; $w1 = (Chrome-Rect "brand").Stored
        Post-Command $CMD_UNDO
        $undone = Window-Size; $w2 = (Chrome-Rect "brand").Stored
        $results += Report ($w1 -eq 150 -and $edited -eq $want -and $undone -eq $want -and $w2 -eq $w0) `
            "E1 brand Width $w0 -> $w1 (want 150): window $edited; Undo: $undone, width $w2 (want $want, $w0)"

        # E2
        Reset-WindowSize
        Select-Widget "brand"
        Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_DELETE
        Sync-Editor -Hwnd $script:ctx.Hwnd
        $gone = (Chrome-Rect "brand").W -eq 0
        Click-Add "Brand"
        $edited = Window-Size; $back = (Chrome-Rect "brand").W -gt 0
        Post-Command $CMD_UNDO
        Post-Command $CMD_UNDO
        $undone = Window-Size; $again = (Chrome-Rect "brand").W -gt 0
        $results += Report ($gone -and $back -and $again -and $edited -eq $want -and $undone -eq $want) `
            "E2 Delete brand ($gone), Add Brand ($back): window $edited; two Undos: $undone, brand on the strip $again (want $want)"

        # E3
        Reset-WindowSize
        Select-Widget "brand"
        $logo0 = Last-Logo
        Click-Button "Replace logo..."
        $edited = Window-Size; $logo1 = Last-Logo
        Post-Command $CMD_UNDO
        $undone = Window-Size; $logo2 = Last-Logo
        $results += Report ($logo1 -eq "assets/images/$logoBase.png" -and $edited -eq $want -and $undone -eq $want -and $logo2 -eq $logo0) `
            "E3 Replace logo: '$logo1', window $edited; Undo: $undone, logo '$logo2' (want $want, '$logo0')"

        # E4
        Reset-WindowSize
        Select-Widget "clock"
        $s0 = Clock-Size
        Type-Size "ClockTextSize" "22" "clock"
        $edited = Window-Size; $s1 = Clock-Size
        Post-Command $CMD_UNDO
        $undone = Window-Size; $s2 = Clock-Size
        $results += Report ($s1 -eq "22" -and $s0 -ne "22" -and $edited -eq $want -and $undone -eq $want -and $s2 -eq $s0) `
            "E4 clock text Size $s0 -> $s1 (want 22): window $edited; Undo: $undone, size $s2 (want $want, $s0)"

        # E5
        Reset-WindowSize
        Click-StripRow
        Type-Size "SizeH" "60"
        $card = Last-SizeCard
        $mark = Get-TraceMark -TracePath $script:tracePath
        [SmokeP]::PostMessageW($script:ctx.Hwnd, $WM_CLOSE, [IntPtr]0, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $script:ctx.Hwnd
        Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_TAB        # from Save to Discard
        Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_RETURN
        $null = $script:ctx.Process.WaitForExit($EXIT_WAIT_MS)
        $line = Wait-Trace -TracePath $script:tracePath -Pattern 'discard reverted=\d+ strip_h=' -Since $mark -TimeoutMs 3000 -NoThrow
        $l = Last-Line 'discard reverted=(\d+) strip_h=([\d.]+) canvas_h=([\d.]+)'
        $ok = $false; $text = "no discard line"
        if ($line -and $l -match 'reverted=(\d+) strip_h=([\d.]+) canvas_h=([\d.]+)') {
            $ok = [int]$Matches[1] -ge 1 -and [double]$Matches[2] -eq $STRIP_H -and [double]$Matches[3] -eq $STRIP_H
            $text = "reverted $($Matches[1]), strip $($Matches[2]), canvas $($Matches[3])"
        }
        $results += Report ($ok -and $null -ne $card -and $card.NowH -eq 60) `
            "E5 strip Height 60 (card $($card.NowH)), close and Discard: $text (want $STRIP_H, $STRIP_H)"
    }
    finally { Stop-Editor -Ctx $script:ctx }
}
finally {
    Remove-Item env:GLAZELINE_TEST_LOGO_PATH -ErrorAction SilentlyContinue
    if ($null -ne $savedDataDir) { $env:GLAZELINE_DATA_DIR = $savedDataDir } else { Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue }
    # The app may still hold the logo open for a moment after it is stopped: retry.
    for ($i = 0; $i -lt 20 -and (Test-Path $logoCopy); ++$i) {
        Remove-Item $logoCopy -Force -ErrorAction SilentlyContinue
        if (Test-Path $logoCopy) { Start-Sleep -Milliseconds 100 }   # retry interval
    }
    if (Test-Path $logoCopy) { Write-Output "WARNING: could not delete $logoCopy" }
    if (-not $imagesDirExisted -and (Test-Path $imagesDir) -and
        -not (Get-ChildItem -Force $imagesDir)) { Remove-Item $imagesDir -Force }
    Remove-Item $srcDir -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0 -and $results.Count -eq 5) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) checks failed)"
exit 1
