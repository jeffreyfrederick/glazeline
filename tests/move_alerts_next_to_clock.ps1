# ──────────────────────────────────────────────────────────────────────
# Moving Alerts next to the clock keeps its text.
#
# The shipped "Ticker with Alerts" (a copy of assets in tests\_runs): alerts (240 px, static)
# then headlines (Fill, seamless with its right edge extended under the clock).
#   V1 — before the move both zones show text.
#   V2 — Move right on alerts puts it in slot 1, next to the clock.
#   V3 — after the move alerts still shows text (headlines' background, extended to the
#        right, was painted over it).
#   V4 — headlines still shows text.
# Reads zone-rect / zone-drawn traces and screen pixels; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "move_alerts_next_to_clock"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$MIN_TEXT_PX  = 40     # bright pixels that mean "text is drawn" (a short word is several hundred)
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Leaf($layout, [string]$id) { return $layout.Zones | Where-Object { $_.Zone -eq $id -and $_.Leaf } | Select-Object -First 1 }

$data = New-AssetsCopy -Name $scenarioName
$ctx = Boot-Editor -ProfileName "Ticker with Alerts" -TracePath $tracePath -WindowW 1920 -WindowH 700 -NoOverlay -DataDir $data
try {
    $before = Wait-StripSettled -TracePath $tracePath
    $a0 = Leaf $before "alerts"; $h0 = Leaf $before "headlines"
    if ($null -eq $a0 -or $null -eq $h0) { throw "INFRA -- no alerts / headlines in the layout trace" }
    $ta0 = Get-ZoneTextPixels -Hwnd $ctx.Hwnd -Zone $a0
    $th0 = Get-ZoneTextPixels -Hwnd $ctx.Hwnd -Zone $h0
    $results += Report (($ta0 -ge $MIN_TEXT_PX) -and ($th0 -ge $MIN_TEXT_PX)) ("V1: before: alerts {0} px, headlines {1} px of text" -f $ta0, $th0)

    Select-RectIdx -Hwnd $ctx.Hwnd -Idx $a0.Idx
    Click-ToolButton -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Move right"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    $after = Wait-StripSettled -TracePath $tracePath
    $a1 = Leaf $after "alerts"; $h1 = Leaf $after "headlines"
    $a1r = Get-ZoneRect -TracePath $tracePath -Zone "alerts"
    $results += Report (($null -ne $a1) -and $a1r.Slot -eq 1 -and $a1.W -gt 0) `
        ("V2: alerts now slot {0}, w {1}" -f $a1r.Slot, $(if ($a1) { $a1.W } else { "-" }))

    $ta1 = Get-ZoneTextPixels -Hwnd $ctx.Hwnd -Zone $a1
    $results += Report ($ta1 -ge $MIN_TEXT_PX) ("V3: after: alerts shows {0} px of text (want >= {1})" -f $ta1, $MIN_TEXT_PX)
    $th1 = Get-ZoneTextPixels -Hwnd $ctx.Hwnd -Zone $h1
    $results += Report ($th1 -ge $MIN_TEXT_PX) ("V4: after: headlines shows {0} px of text" -f $th1)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
