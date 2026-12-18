# ──────────────────────────────────────────────────────────────────────
# Free sizing, rule 3: what the drag shows is what the drop gives.
#
#   V1 — Grid cell limit (Dashboard 2x2, cell_a, made Fixed in the inspector). Shrink cell_a's width by 100 px, then
#        drag its right edge 300 px right, far past its cell. The stored width stops at
#        the cell (before, the drop stored the overshoot and the layout cut it back).
#   V2 — Centered zone (Inset Card, card_l: align center, row_height 240). Drag its bottom
#        edge 20 px up: only the bottom moves (its height becomes Fixed, a margin keeps it
#        centered where it was), so the top stays and the height drops by the pointer travel.
#
# Reads the zone-rect test trace; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "resize_preview_matches_drop"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

# V1 — grid cell limit.
$ctx = Boot-Editor -ProfileName "Dashboard 2x2" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    $a0 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "cell_a"
    # A drag never changes a zone's kind: make cell_a's width Fixed first (the
    # inspector's Width control); it keeps the width it had.
    $rFixed = Get-SegmentRect -TracePath $tracePath -FieldId "WidthKind" -Choice "Fixed" -Zone "cell_a"
    if ($null -eq $rFixed) { throw "Width Fixed segment never emitted for cell_a" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rFixed
    Sync-Editor -Hwnd $ctx.Hwnd
    $a0 = Get-ZoneRect -TracePath $tracePath -Zone "cell_a"
    $hy = $a0.Y + [int]($a0.H / 2)
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 ($a0.X + $a0.W) -Y0 $hy -X1 ($a0.X + $a0.W - 100) -Y1 $hy
    $a1 = Get-ZoneRect -TracePath $tracePath -Zone "cell_a"
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 ($a1.X + $a1.W) -Y0 $hy -X1 ($a1.X + $a1.W + 300) -Y1 $hy
    $a2 = Get-ZoneRect -TracePath $tracePath -Zone "cell_a"
    # The cell is cell_a's starting width (it filled its cell). Screen scale is 1:1 at
    # this window size only if w matches the 397 px the layout gives; compare in screen px.
    $ok = ($a1.CW -ne "-") -and ($a2.CW -ne "-") -and ([double]$a2.CW -le [double]$a0.W + 1) -and
          ([Math]::Abs($a2.W - $a0.W) -le 1)
    $results += Report $ok ("V1: grid cell_a stored width {0} after overshoot (cell {1}, shrunk to {2})" -f `
        $a2.CW, $a0.W, $a1.CW)
}
finally { Stop-Editor -Ctx $ctx }

# V2 — centered zone: the bottom moves, the top stays (step 6: the side you drag moves).
$ctx = Boot-Editor -ProfileName "Inset Card (P23)" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    $c0 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "card_l"
    $scale = $c0.W / 280.0          # card_l is 280 wide in the file
    $mx = $c0.X + [int]($c0.W / 2)
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $mx -Y0 ($c0.Y + $c0.H) -X1 $mx -Y1 ($c0.Y + $c0.H - 20)
    $c1 = Get-ZoneRect -TracePath $tracePath -Zone "card_l"
    $wantH  = 240 - 20 / $scale
    $ok = ($c1.CH -ne "-") -and ([Math]::Abs([double]$c1.CH - $wantH) -le 2) -and
          ([Math]::Abs($c1.Y - $c0.Y) -le 1)
    $results += Report $ok ("V2: centered card_l height {0} (want ~{1:N0}), top {2} -> {3}" -f `
        $c1.CH, $wantH, $c0.Y, $c1.Y)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
