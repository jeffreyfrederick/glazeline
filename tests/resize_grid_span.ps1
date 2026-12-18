# ──────────────────────────────────────────────────────────────────────
# Free sizing, option 5: grid edges take whole cells (colSpan / rowSpan).
#
# Padded Dashboard (P23): grid 3x2, gap 8; p23_a, p23_b, p23_c, p23_d, then p23_e spanning
# two columns, so all six cells are taken.
#   V1 — Drag p23_e's right edge one cell left: it spans one column and still fills it
#        (no cell width stored).
#   V2 — Drag p23_a's right edge two cells right: it takes one more cell only (span 2),
#        the most that leaves every child inside the grid.
#   V3 — One Undo puts p23_a back to one cell.
#   V4 — A short drag inside the cell (less than half a cell) keeps the span and sizes the
#        zone inside its cell (p23_c, made Fixed in the inspector first: a drag never
#        changes a zone's kind).
#
# Reads the zone-rect test trace; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "resize_grid_span"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$WM_COMMAND = 0x0111
$CMD_UNDO = 12

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Drag-RightEdge($z, [int]$dx) {
    $hy = $z.Y + [int]($z.H / 2)
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 ($z.X + $z.W) -Y0 $hy -X1 ($z.X + $z.W + $dx) -Y1 $hy -Steps 8
}

$ctx = Boot-Editor -ProfileName "Padded Dashboard (P23)" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    $c0 = Get-ZoneRect -TracePath $tracePath -Zone "p23_c"
    $e0 = Get-ZoneRect -TracePath $tracePath -Zone "p23_e"
    $gapPx = $e0.W - 2 * $c0.W           # the 8 px gap, in screen px
    $step  = $c0.W + $gapPx              # one cell plus its gap

    # V1
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "p23_e" | Out-Null
    Drag-RightEdge $e0 (-$step)
    $e1 = Get-ZoneRect -TracePath $tracePath -Zone "p23_e"
    $results += Report (($e1.ColSpan -eq 1) -and ($e1.CW -eq "-") -and ([Math]::Abs($e1.W - $c0.W) -le 1)) `
        ("V1: p23_e span {0}x{1}, cw {2}, w {3} (one cell {4})" -f $e1.ColSpan, $e1.RowSpan, $e1.CW, $e1.W, $c0.W)

    # V2
    $a0 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "p23_a"
    Drag-RightEdge $a0 (2 * $step)
    $a1 = Get-ZoneRect -TracePath $tracePath -Zone "p23_a"
    $results += Report (($a1.ColSpan -eq 2) -and ([Math]::Abs($a1.W - $e0.W) -le 1)) `
        ("V2: p23_a span {0}x{1}, w {2} (two cells {3})" -f $a1.ColSpan, $a1.RowSpan, $a1.W, $e0.W)

    # V3
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $a2 = Get-ZoneRect -TracePath $tracePath -Zone "p23_a"
    $results += Report ($a2.ColSpan -eq 1) ("V3: Undo: p23_a span {0}x{1}" -f $a2.ColSpan, $a2.RowSpan)

    # V4
    $c1 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "p23_c"
    # A drag never changes a zone's kind: make p23_c's width Fixed first (the inspector's
    # Width control), so its edge has something to size.
    $rFixed = Get-SegmentRect -TracePath $tracePath -FieldId "WidthKind" -Choice "Fixed" -Zone "p23_c"
    if ($null -eq $rFixed) { throw "Width Fixed segment never emitted for p23_c" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rFixed
    Sync-Editor -Hwnd $ctx.Hwnd
    $c1 = Get-ZoneRect -TracePath $tracePath -Zone "p23_c"
    Drag-RightEdge $c1 (-[int]($step / 4))
    $c2 = Get-ZoneRect -TracePath $tracePath -Zone "p23_c"
    $results += Report (($c2.ColSpan -eq 1) -and ($c2.CW -ne "-") -and ($c2.W -lt $c1.W)) `
        ("V4: short drag: p23_c span {0}x{1}, cw {2}, w {3} -> {4}" -f $c2.ColSpan, $c2.RowSpan, $c2.CW, $c1.W, $c2.W)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
