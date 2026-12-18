# ──────────────────────────────────────────────────────────────────────
# Moving Headlines to the left of Alerts keeps Alerts on the strip.
#
# The shipped "Ticker with Alerts" (a copy of assets in tests\_runs): alerts (240 px, static)
# then headlines (Fill, seamless with its right edge extended under the clock).
#   V1 — Move left on headlines puts it in slot 0 and alerts in slot 1, both wider than 0.
#   V2 — alerts still shows its text (headlines' extended background was painted over the
#        whole of alerts, which looked like alerts was gone).
#   V3 — Undo puts alerts back in slot 0.
#   V4 — dragging headlines onto alerts (real cursor) makes the same move.
#   V5 — after the drag alerts still shows its text.
# Reads zone-rect / zone-drawn traces and screen pixels; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "move_headlines_left_of_alerts"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$MIN_TEXT_PX  = 40     # bright pixels that mean "text is drawn" (a short word is several hundred)
$WM_COMMAND   = 0x0111
$CMD_UNDO     = 12
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Leaf($layout, [string]$id) { return $layout.Zones | Where-Object { $_.Zone -eq $id -and $_.Leaf } | Select-Object -First 1 }
function Slot([string]$id) { return (Get-ZoneRect -TracePath $tracePath -Zone $id).Slot }

$data = New-AssetsCopy -Name $scenarioName
$ctx = Boot-Editor -ProfileName "Ticker with Alerts" -TracePath $tracePath -WindowW 1920 -WindowH 700 -NoOverlay -DataDir $data
try {
    $before = Wait-StripSettled -TracePath $tracePath
    $h0 = Leaf $before "headlines"
    if ($null -eq $h0 -or $null -eq (Leaf $before "alerts")) { throw "INFRA -- no alerts / headlines in the layout trace" }

    # V1 / V2: Move left
    Select-RectIdx -Hwnd $ctx.Hwnd -Idx $h0.Idx
    Click-ToolButton -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Move left"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    $l1 = Wait-StripSettled -TracePath $tracePath
    $a1 = Leaf $l1 "alerts"; $h1 = Leaf $l1 "headlines"
    $ok = ($null -ne $a1) -and ($null -ne $h1) -and (Slot "headlines") -eq 0 -and (Slot "alerts") -eq 1 -and $a1.W -gt 0 -and $h1.W -gt 0
    $results += Report $ok ("V1: Move left: headlines slot {0}, alerts slot {1} w {2}" -f (Slot "headlines"), (Slot "alerts"), $(if ($a1) { $a1.W } else { "-" }))
    $ta1 = $(if ($a1) { Get-ZoneTextPixels -Hwnd $ctx.Hwnd -Zone $a1 } else { 0 })
    $results += Report ($ta1 -ge $MIN_TEXT_PX) ("V2: alerts shows {0} px of text (want >= {1})" -f $ta1, $MIN_TEXT_PX)

    # V3: Undo
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    $l2 = Wait-StripSettled -TracePath $tracePath
    $results += Report ((Slot "alerts") -eq 0 -and (Slot "headlines") -eq 1) ("V3: Undo: alerts slot {0}, headlines slot {1}" -f (Slot "alerts"), (Slot "headlines"))

    # V4 / V5: drag headlines onto alerts
    $h2 = Leaf $l2 "headlines"; $a2 = Leaf $l2 "alerts"
    # Drop on alerts' left quarter: past its middle, which is where the drag reorders.
    Drag-RealMouse -Hwnd $ctx.Hwnd -X0 ($h2.X + [int]($h2.W / 2)) -Y0 ($h2.Y + [int]($h2.H / 2)) `
               -X1 ($a2.X + [int]($a2.W / 4)) -Y1 ($a2.Y + [int]($a2.H / 2))
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    $l3 = Wait-StripSettled -TracePath $tracePath
    $a3 = Leaf $l3 "alerts"
    $results += Report ((Slot "headlines") -eq 0 -and (Slot "alerts") -eq 1 -and $a3.W -gt 0) `
        ("V4: drag: headlines slot {0}, alerts slot {1} w {2}" -f (Slot "headlines"), (Slot "alerts"), $a3.W)
    $ta3 = Get-ZoneTextPixels -Hwnd $ctx.Hwnd -Zone $a3
    $results += Report ($ta3 -ge $MIN_TEXT_PX) ("V5: alerts shows {0} px of text (want >= {1})" -f $ta3, $MIN_TEXT_PX)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
