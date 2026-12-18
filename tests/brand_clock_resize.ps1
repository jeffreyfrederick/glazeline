# ──────────────────────────────────────────────────────────────────────
# Brand and clock on the canvas (phase 2b, option 6).
#
# Profile 1 inherits the template's widths (brand 60, clock 140): a format 1 file with no
# width, so on load the brand item gets the template's 60 (stored 60).
#   V1 — Click inside the brand: it is selected and the tag reads "Brand · widget".
#   V2 — Click on its right-edge handle without moving: the stored width stays 60.
#   V3 — Drag the handle 40 screen px right: brand.width is stored as an explicit
#        width, wider than 60, and the brand's rect grows by the same amount.
#   V4 — One Undo puts the stored width back to 60.
#   V5 — Select the clock and drag its left-edge handle 30 px left: the clock's stored
#        width becomes larger than 140 and it stays pinned to the right edge.
#   V6 — Clicking a zone clears the brand / clock selection.
#
# Reads the chrome-rect and selection-tag test traces; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "brand_clock_resize"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$WM_COMMAND = 0x0111
$CMD_UNDO = 12

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-ChromeRect([string]$which) {
    $pat = "chrome-rect which=$which stored=(\d+) selected=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pat) { $m = $Matches.Clone() } }
    if ($null -eq $m) { throw "no chrome-rect for $which" }
    return [pscustomobject]@{ Stored = [int]$m[1]; Selected = [int]$m[2]; X = [int]$m[3];
                              Y = [int]$m[4]; W = [int]$m[5]; H = [int]$m[6] }
}
function Get-LastTag {
    $t = Select-String -Path $tracePath -Pattern 'selection-tag text="([^"]*)"' | Select-Object -Last 1
    if ($t) { return $t.Matches[0].Groups[1].Value } else { return "" }
}

$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {

    # V1
    $b0 = Get-ChromeRect "brand"
    Click-At -Hwnd $ctx.Hwnd -X ($b0.X + [int]($b0.W / 2)) -Y ($b0.Y + [int]($b0.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $b1 = Get-ChromeRect "brand"
    $tag = Get-LastTag
    $results += Report (($b1.Selected -eq 1) -and ($tag -eq "Brand · widget")) `
        ("V1: brand selected={0}, tag '{1}'" -f $b1.Selected, $tag)

    # V2
    $hx = $b1.X + $b1.W; $hy = $b1.Y + [int]($b1.H / 2)
    Click-At -Hwnd $ctx.Hwnd -X $hx -Y $hy
    Sync-Editor -Hwnd $ctx.Hwnd
    $b2 = Get-ChromeRect "brand"
    $results += Report (($b2.Stored -eq 60) -and ($b2.W -eq $b1.W)) `
        ("V2: click on the handle: stored {0}, w {1}" -f $b2.Stored, $b2.W)

    # V3
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $hx -Y0 $hy -X1 ($hx + 40) -Y1 $hy
    $b3 = Get-ChromeRect "brand"
    $results += Report (($b3.Stored -gt 60) -and ($b3.W -ge $b1.W + 38) -and ($b3.W -le $b1.W + 42)) `
        ("V3: drag +40: stored {0}, screen w {1} -> {2}" -f $b3.Stored, $b1.W, $b3.W)

    # V4
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $b4 = Get-ChromeRect "brand"
    $results += Report (($b4.Stored -eq 60) -and ($b4.W -eq $b1.W)) `
        ("V4: Undo: stored {0}, w {1}" -f $b4.Stored, $b4.W)

    # V5
    $c0 = Get-ChromeRect "clock"
    Click-At -Hwnd $ctx.Hwnd -X ($c0.X + [int]($c0.W / 2)) -Y ($c0.Y + [int]($c0.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $cx = $c0.X; $cy = $c0.Y + [int]($c0.H / 2)
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $cx -Y0 $cy -X1 ($cx - 30) -Y1 $cy
    $c1 = Get-ChromeRect "clock"
    $rightKept = [Math]::Abs(($c1.X + $c1.W) - ($c0.X + $c0.W)) -le 1
    $results += Report (($c1.Stored -gt 140) -and $rightKept -and ($c1.Selected -eq 1)) `
        ("V5: clock drag -30: stored {0}, right edge {1} -> {2}" -f $c1.Stored, ($c0.X + $c0.W), ($c1.X + $c1.W))

    # V6 — click the middle of the strip, between brand and clock.
    $midX = [int](($b4.X + $b4.W + $c1.X) / 2)
    Click-At -Hwnd $ctx.Hwnd -X $midX -Y $cy
    Sync-Editor -Hwnd $ctx.Hwnd
    $c2 = Get-ChromeRect "clock"; $b5 = Get-ChromeRect "brand"
    $results += Report (($c2.Selected -eq 0) -and ($b5.Selected -eq 0)) `
        ("V6: zone click clears it: brand {0}, clock {1}" -f $b5.Selected, $c2.Selected)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
