# ──────────────────────────────────────────────────────────────────────
# Free sizing: one drag is one undo step, however many mouse moves it took.
#
# Resize Test Row: drag rt_d's right edge 80 px in twelve moves. One Undo puts rt_d and
# rt_e back exactly (flex 1 and flex 2); one Redo brings the dragged result back.
#
# Reads the zone-rect test trace; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "resize_one_undo_step"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$WM_COMMAND = 0x0111
$CMD_UNDO = 12
$CMD_REDO = 13

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

$ctx = Boot-Editor -ProfileName "Resize Test Row" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    $d0 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_d"
    $hy = $d0.Y + [int]($d0.H / 2)
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 ($d0.X + $d0.W) -Y0 $hy -X1 ($d0.X + $d0.W + 80) -Y1 $hy -Steps 12
    $d1 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $e1 = Get-ZoneRect -TracePath $tracePath -Zone "rt_e"
    $results += Report ($d1.Main -ne "flex:1.000") ("setup: drag changed rt_d to {0}" -f $d1.Main)

    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $d2 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $e2 = Get-ZoneRect -TracePath $tracePath -Zone "rt_e"
    $results += Report ($d2.Main -eq "flex:1.000" -and $e2.Main -eq "flex:2.000" -and $d2.W -eq $d0.W) `
        ("V1: one Undo restores rt_d {0} w={1}, rt_e {2}" -f $d2.Main, $d2.W, $e2.Main)

    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_REDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $d3 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $e3 = Get-ZoneRect -TracePath $tracePath -Zone "rt_e"
    $results += Report ($d3.Main -eq $d1.Main -and $e3.Main -eq $e1.Main) `
        ("V2: one Redo brings back rt_d {0}, rt_e {1}" -f $d3.Main, $e3.Main)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
