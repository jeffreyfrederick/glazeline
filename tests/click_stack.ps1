# ──────────────────────────────────────────────────────────────────────
# A click selects what is visible; a repeat click selects what is underneath.
#
# Profile 3, real default view (strip centered and fitted, Overlay off). The brand takes its
# own space, so no zone lies under it: only the strip itself.
#   V1 — Click the middle of the brand: the brand is selected.
#   V2 — Click the same spot again: the strip (the root that holds every zone).
#   V3 — Keep clicking the same spot: the stack comes back round to the brand.
#   V4 — Click the middle of "main" (a new spot): "main" is selected.
#   V5 — Press the same spot again and drag: the drag starts on "main", not its row, and
#        "main" stays selected after the drop.
#   V6 — Double-click on the brand stays in Design; double-click on "main" enters Content
#        mode with "main".
#
# Reads the selection-tag, chrome-rect, zone-rect and drag test traces; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "click_stack"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-ChromeRect([string]$which) {
    $pat = "chrome-rect which=$which stored=(\d+) selected=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pat) { $m = $Matches.Clone() } }
    if ($null -eq $m) { throw "no chrome-rect for $which" }
    return [pscustomobject]@{ Selected = [int]$m[2]; X = [int]$m[3]; Y = [int]$m[4];
                              W = [int]$m[5]; H = [int]$m[6] }
}
function Get-LastTag {
    $t = Select-String -Path $tracePath -Pattern 'selection-tag text="([^"]*)"' | Select-Object -Last 1
    if ($t) { return $t.Matches[0].Groups[1].Value } else { return "" }
}
function Click-Settle([int]$x, [int]$y) {
    Click-At -Hwnd $ctx.Hwnd -X $x -Y $y
    Sync-Editor -Hwnd $ctx.Hwnd
}

$env:GLAZELINE_DRAG_TRACE = "1"
$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath -WindowW 1920 -WindowH 900 `
                   -AutoFit -NoOverlay
try {
    $b  = Get-ChromeRect "brand"
    $bx = $b.X + [int]($b.W / 2); $by = $b.Y + [int]($b.H / 2)

    # V1
    Click-Settle $bx $by
    $t1 = Get-LastTag
    $results += Report (((Get-ChromeRect "brand").Selected -eq 1) -and ($t1 -like "Brand*")) `
        ("V1: brand click selects '{0}'" -f $t1)

    # V2
    Click-Settle $bx $by
    $t2 = Get-LastTag
    $results += Report ($t2 -like "Strip*") ("V2: same spot again selects '{0}'" -f $t2)

    # V3
    $seen = @($t1, $t2); $back = $false
    for ($i = 0; $i -lt 6; ++$i) {
        Click-Settle $bx $by
        $t = Get-LastTag
        if ($t -eq $t1) { $back = $true; break }
        $seen += $t
    }
    $distinct = ($seen | Select-Object -Unique).Count -eq $seen.Count
    $results += Report ($back -and $distinct -and $seen.Count -ge 2) `
        ("V3: stack {0} -> back to '{1}': {2}" -f ($seen -join " | "), $t1, $back)

    # V4
    $m  = Get-ZoneRect -TracePath $tracePath -Zone "main"
    $mx = $m.X + [int]($m.W / 2); $my = $m.Y + [int]($m.H / 2)
    Click-Settle $mx $my
    $t4 = Get-LastTag
    $results += Report ($t4 -like "main*") ("V4: click on main selects '{0}'" -f $t4)

    # V5
    Drag-Mouse -Hwnd $ctx.Hwnd -X0 $mx -Y0 $my -X1 ($mx + 80) -Y1 $my
    $cand = Select-String -Path $tracePath -Pattern 'drag: candidate-begin zone=(\d+)' | Select-Object -Last 1
    $candIdx = if ($cand) { [int]$cand.Matches[0].Groups[1].Value } else { -1 }
    $t5 = Get-LastTag
    $results += Report (($candIdx -eq $m.Idx) -and ($t5 -like "main*")) `
        ("V5: repeat press drags zone {0} (main is {1}); selection '{2}'" -f $candIdx, $m.Idx, $t5)

    # V6
    $contents = @(Select-String -Path $tracePath -Pattern '\[editor\] mode=Content').Count
    DblClick-At -Hwnd $ctx.Hwnd -X $bx -Y $by
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Report (@(Select-String -Path $tracePath -Pattern '\[editor\] mode=Content').Count -eq $contents) `
        "V6a: double-click on the brand stays in Design"
    $mp = Get-ZonePoint -TracePath $tracePath -Zone "main"   # where main is after V5's drop
    DblClick-At -Hwnd $ctx.Hwnd -X $mp.X -Y $mp.Y
    Sync-Editor -Hwnd $ctx.Hwnd
    $mode = Get-EditorMode -TracePath $tracePath
    $results += Report (($null -ne $mode) -and $mode.Mode -eq "Content" -and $mode.Zone -eq "main") `
        ("V6b: double-click on main enters {0}" -f $(if ($mode) { "$($mode.Mode) '$($mode.Zone)'" } else { "nothing" }))
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_DRAG_TRACE -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
