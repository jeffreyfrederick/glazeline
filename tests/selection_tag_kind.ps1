# ──────────────────────────────────────────────────────────────────────
# The selected zone's tag shows its name and size kind (phase 2b).
#
# Resize Test Row: rt_c is fixed at 200 px, rt_d fills.
#   V1 — Selecting rt_d shows "rt_d · Fill".
#   V2 — Selecting rt_c shows "rt_c · 200 px".
#   V3 — Dragging rt_c's right edge 40 canvas px right (screen px scaled by the fit) updates it to "rt_c · 240 px".
#
# Reads the selection-tag test trace; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "selection_tag_kind"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$dot = [char]0x00B7

function Get-Tag {
    $m = Select-String -Path $tracePath -Pattern 'selection-tag text="(.*)"' -Encoding UTF8 |
         ForEach-Object { $_.Matches[0].Groups[1].Value }
    if ($m) { return @($m)[-1] }
    return ""
}
function Check($ok, $label, $got) {
    Write-Host ("  {0}  {1}: '{2}'" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $label, $got)
    return $ok
}

$ctx = Boot-Editor -ProfileName "Resize Test Row" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_d" | Out-Null
    $t = Get-Tag; $results += Check ($t -eq "rt_d $dot Fill") "V1 fill zone" $t

    $c = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_c"
    $t = Get-Tag; $results += Check ($t -eq "rt_c $dot 200 px") "V2 fixed zone" $t

    # rt_c is 200 canvas px wide; the canvas may be scaled down to fit.
    $dxScreen = [int][Math]::Round(40 * $c.W / 200.0)
    $hy = $c.Y + [int]($c.H / 2)
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 ($c.X + $c.W) -Y0 $hy -X1 ($c.X + $c.W + $dxScreen) -Y1 $hy
    $t = Get-Tag; $results += Check ($t -match "^rt_c $dot 2(39|40|41) px$") "V3 after drag" $t
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
