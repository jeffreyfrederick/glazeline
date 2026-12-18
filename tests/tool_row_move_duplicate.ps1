# ──────────────────────────────────────────────────────────────────────
# Tool row Move left / Move right / Duplicate (phase 2b).
#
# Resize Test Row: rt_a, rt_b, rt_c, rt_d, rt_e in one row.
#   V1 — Select rt_b, click Move right: rt_b is now third (slot 2), rt_c second, and rt_b
#        stays selected (a second Move right takes it to slot 3).
#   V2 — One Undo per move: two Undos put rt_b back at slot 1.
#   V3 — Select rt_c, click Duplicate: a new zone appears right after it (slot 3) with the
#        same fixed size (size:200); rt_c stays at slot 2.
#   V4 — Move left is unavailable on the first zone: clicking it on rt_a changes nothing.
#
# Reads the zone-rect and tool-rect test traces; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "tool_row_move_duplicate"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$WM_COMMAND = 0x0111
$CMD_UNDO = 12

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Click-Tool([string]$label) {
    $pat = "tool-rect label=`"$([regex]::Escape($label))`" x=(\d+) y=(\d+) w=(\d+) h=(\d+)"
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pat) { $m = $Matches.Clone() } }
    if ($null -eq $m) { throw "no tool-rect for '$label'" }
    Click-At -Hwnd $ctx.Hwnd -X ([int]$m[1] + [int]([int]$m[3] / 2)) -Y ([int]$m[2] + [int]([int]$m[4] / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}

$ctx = Boot-Editor -ProfileName "Resize Test Row" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    # V1
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_b" | Out-Null
    Click-Tool "Move right"
    $b = Get-ZoneRect -TracePath $tracePath -Zone "rt_b"
    $c = Get-ZoneRect -TracePath $tracePath -Zone "rt_c"
    $ok1 = ($b.Slot -eq 2) -and ($c.Slot -eq 1)
    Click-Tool "Move right"
    $b2 = Get-ZoneRect -TracePath $tracePath -Zone "rt_b"
    $results += Report ($ok1 -and $b2.Slot -eq 3) ("V1: Move right: rt_b slot {0} then {1}, rt_c slot {2}" -f $b.Slot, $b2.Slot, $c.Slot)

    # V2
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $b3 = Get-ZoneRect -TracePath $tracePath -Zone "rt_b"
    $results += Report ($b3.Slot -eq 1) ("V2: two Undos: rt_b slot {0}" -f $b3.Slot)

    # V3
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_c" | Out-Null
    Click-Tool "Duplicate"
    # The copy is whichever zone now sits at slot 3 of the row (latest trace block).
    $at3 = Select-String -Path $tracePath -Pattern 'zone-rect idx=\d+ zone="([^"]+)" parent=0 slot=3 ' |
           Select-Object -Last 1
    $newId = if ($at3) { $at3.Matches[0].Groups[1].Value } else { "" }
    if ($newId -eq "rt_d") { $newId = "" }
    $n = if ($newId) { Get-ZoneRect -TracePath $tracePath -Zone $newId } else { $null }
    $c4 = Get-ZoneRect -TracePath $tracePath -Zone "rt_c"
    $ok = ($null -ne $n) -and ($n.Slot -eq 3) -and ($n.Main -eq "size:200") -and ($c4.Slot -eq 2)
    $results += Report $ok ("V3: Duplicate rt_c -> '{0}' slot {1} {2}; rt_c slot {3}" -f `
        $newId, $(if ($n) { $n.Slot } else { "-" }), $(if ($n) { $n.Main } else { "-" }), $c4.Slot)

    # V4
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_a" | Out-Null
    Click-Tool "Move left"
    $a = Get-ZoneRect -TracePath $tracePath -Zone "rt_a"
    $results += Report ($a.Slot -eq 0) ("V4: Move left on the first zone: rt_a slot {0}" -f $a.Slot)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
