# ──────────────────────────────────────────────────────────────────────
# Free sizing, rule 4: a width typed into the inspector stops at the space the parent
# leaves the zone, the same limit a drag stops at.
#
# Resize Test Row: container 1600 less the brand (60) and clock (140) = a 1400 row, gap 4
# (16 in all), rt_b 150, rt_c 200 fixed, rt_d and rt_e fill (each keeps at least 24). Typing
# 5000 into rt_a's W stores 1400 - 150 - 200 - 24 - 24 - 16 = 986.
#
# Reads the zone-rect test trace; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "resize_typed_limit"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$VK_RETURN = 0x0D

$ctx = Boot-Editor -ProfileName "Resize Test Row" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_a" | Out-Null
    $rW = Get-FieldRect -TracePath $tracePath -FieldId "SizeW" -Zone "rt_a"
    if ($null -eq $rW) { throw "SizeW rect never emitted for rt_a" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rW
    Type-Text -Hwnd $ctx.Hwnd -Text "5000"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $a = Get-ZoneRect -TracePath $tracePath -Zone "rt_a"
    $ok = $a.Main -eq "size:986"
    Write-Host ("  {0}  V1: typed 5000 into rt_a W stores {1} (want size:986)" -f `
        ($(if ($ok) {"PASS"} else {"FAIL"})), $a.Main)
    $results += $ok
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
