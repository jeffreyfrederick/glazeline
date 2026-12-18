# ──────────────────────────────────────────────────────────────────────
# Free sizing: the edge two zones share moves space between them. The zone you drag gets
# the size it now has (Fixed); the neighbor keeps its kind (fill stays fill, fixed stays
# fixed). Resize Test Row: rt_a 100, rt_b 150, rt_c 200 (fixed), rt_d flex 1, rt_e flex 2,
# gap 4. Each drag is undone before the next.
#
#   V1 — Fill | fill: drag rt_d's right edge 60 px right. rt_d becomes Fixed, 60 wider;
#        rt_e stays flex and shrinks by 60; the fixed zones do not move.
#   V2 — Fixed | fill: drag rt_c's right edge 40 px right. rt_c stays fixed (size 240);
#        rt_d stays flex and shrinks by 40; rt_e keeps its width.
#   V3 — Leading edge, fill | fixed: drag rt_d's left edge 30 px right (the edge it
#        shares with rt_c). rt_c grows by 30 and stays fixed; rt_d becomes Fixed, its
#        right edge where it was.
#
# Widths are compared within 2 px (flex weights are kept to three decimals).
# Reads the zone-rect test trace; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "resize_fill_stays_fill"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$tol = 2
$WM_COMMAND = 0x0111
$CMD_UNDO = 12

function Near($a, $b) { return [Math]::Abs($a - $b) -le $tol }
function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Undo {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}

$ctx = Boot-Editor -ProfileName "Resize Test Row" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    $a0 = Get-ZoneRect -TracePath $tracePath -Zone "rt_a"
    $c0 = Get-ZoneRect -TracePath $tracePath -Zone "rt_c"
    $e0 = Get-ZoneRect -TracePath $tracePath -Zone "rt_e"

    # V1 — fill | fill.
    $d0 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_d"
    $hy = $d0.Y + [int]($d0.H / 2)
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 ($d0.X + $d0.W) -Y0 $hy -X1 ($d0.X + $d0.W + 60) -Y1 $hy
    $d1 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $e1 = Get-ZoneRect -TracePath $tracePath -Zone "rt_e"
    $c1 = Get-ZoneRect -TracePath $tracePath -Zone "rt_c"
    $ok = $d1.Main -like "size:*" -and $e1.Main -like "flex:*" -and
          (Near $d1.W ($d0.W + 60)) -and (Near $e1.W ($e0.W - 60)) -and
          $c1.Main -eq "size:200" -and $c1.X -eq $c0.X -and $d1.X -eq $d0.X
    $results += Report $ok ("V1: fill|fill rt_d {0} w={1} (want ~{2}), rt_e {3} w={4} (want ~{5}), rt_c {6}" -f `
        $d1.Main, $d1.W, ($d0.W + 60), $e1.Main, $e1.W, ($e0.W - 60), $c1.Main)
    Undo

    # V2 — fixed | fill.
    $c1 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_c"
    $d1 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $e1 = Get-ZoneRect -TracePath $tracePath -Zone "rt_e"
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 ($c1.X + $c1.W) -Y0 $hy -X1 ($c1.X + $c1.W + 40) -Y1 $hy
    $c2 = Get-ZoneRect -TracePath $tracePath -Zone "rt_c"
    $d2 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $e2 = Get-ZoneRect -TracePath $tracePath -Zone "rt_e"
    $ok = $c2.Main -eq "size:240" -and $d2.Main -like "flex:*" -and
          (Near $d2.W ($d1.W - 40)) -and (Near $e2.W $e1.W)
    $results += Report $ok ("V2: fixed|fill rt_c {0}, rt_d {1} w={2} (want ~{3}), rt_e w={4} (want ~{5})" -f `
        $c2.Main, $d2.Main, $d2.W, ($d1.W - 40), $e2.W, $e1.W)
    Undo

    # V3 — leading edge of a fill zone against a fixed one.
    $d2 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_d"
    $c2 = Get-ZoneRect -TracePath $tracePath -Zone "rt_c"
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $d2.X -Y0 $hy -X1 ($d2.X + 30) -Y1 $hy
    $c3 = Get-ZoneRect -TracePath $tracePath -Zone "rt_c"
    $d3 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $a3 = Get-ZoneRect -TracePath $tracePath -Zone "rt_a"
    $ok = $c3.Main -eq ("size:{0}" -f ((Get-MainValue $c2.Main) + 30)) -and $d3.Main -like "size:*" -and
          (Near $d3.W ($d2.W - 30)) -and (Near ($d3.X + $d3.W) ($d2.X + $d2.W)) -and $a3.X -eq $a0.X
    $results += Report $ok ("V3: leading edge rt_c {0} (was {1}), rt_d {2} w={3} (want ~{4})" -f `
        $c3.Main, $c2.Main, $d3.Main, $d3.W, ($d2.W - 30))
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
