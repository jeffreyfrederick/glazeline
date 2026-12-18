# ──────────────────────────────────────────────────────────────────────
# Free sizing, rule 1: a click on a resize handle, or a drag that comes back to where it
# started, changes nothing.
#
#   V1 — Click (no movement) on the right-edge handle of a fill zone (rt_d, flex 1 in the
#        Resize Test Row layout): it stays flex 1 and keeps its width.
#   V2 — Drag that handle 40 px right and back to the start before letting go: still
#        flex 1, same width; the fixed neighbor rt_c is untouched.
#
# Reads the zone-rect test trace; never saves, so the fixture file is not touched.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "resize_click_no_change"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()

$ctx = Boot-Editor -ProfileName "Resize Test Row" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    $d0 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_d"
    $c0 = Get-ZoneRect -TracePath $tracePath -Zone "rt_c"
    $hx = $d0.X + $d0.W
    $hy = $d0.Y + [int]($d0.H / 2)

    # V1 — click on the handle.
    Click-At -Hwnd $ctx.Hwnd -X $hx -Y $hy
    Sync-Editor -Hwnd $ctx.Hwnd
    $d1 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $v1 = ($d1.Main -eq "flex:1.000") -and ($d1.W -eq $d0.W)
    Write-Output ("  {0}  V1: click on handle keeps rt_d {1} w={2} (was {3} w={4})" -f `
        ($(if ($v1) {"PASS"} else {"FAIL"})), $d1.Main, $d1.W, $d0.Main, $d0.W)
    $results += $v1

    # V2 — out and back.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_LBUTTONDOWN, [IntPtr]$MK_LBUTTON, (MakeLParam $hx $hy)) | Out-Null
    Start-Sleep -Milliseconds 60   # input pacing: press, then move
    foreach ($dx in 10, 20, 40, 20, 0) {
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_MOUSEMOVE, [IntPtr]$MK_LBUTTON,
                               (MakeLParam ($hx + $dx) $hy)) | Out-Null
        Start-Sleep -Milliseconds 30   # input pacing: the pointer's speed
    }
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_LBUTTONUP, [IntPtr]0, (MakeLParam $hx $hy)) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $d2 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $c2 = Get-ZoneRect -TracePath $tracePath -Zone "rt_c"
    $v2 = ($d2.Main -eq "flex:1.000") -and ($d2.W -eq $d0.W) -and ($c2.Main -eq $c0.Main)
    Write-Output ("  {0}  V2: drag out and back keeps rt_d {1} w={2}, rt_c {3}" -f `
        ($(if ($v2) {"PASS"} else {"FAIL"})), $d2.Main, $d2.W, $c2.Main)
    $results += $v2
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
