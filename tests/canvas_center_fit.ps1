# ──────────────────────────────────────────────────────────────────────
# Canvas placement and Overlay default (phase 2b).
#
# Boots with the real placement (-AutoFit) and Overlay at its default (-NoOverlay).
#   V1 — Profile 1 (800 x 74, smaller than the canvas): shown at 100%, centered in the
#        canvas both ways.
#   V2 — Overlay starts off in the editor.
#   V3 — Resize Test Row in a narrow window (strip wider than the canvas): scaled down
#        to fit, below 100%, and still centered.
#
# Reads the strip-size and zone-rect test traces; never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "canvas_center_fit"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-Placement {
    $m = Select-String -Path $tracePath -Pattern 'strip-size w=(\d+) h=(\d+) .* view=(-?\d+),(-?\d+),(\d+),(\d+) zoom=([\d.]+) overlay=(\d)' |
         Select-Object -Last 1
    $g = $m.Matches[0].Groups
    $r = Select-String -Path $tracePath -Pattern 'zone-rect idx=0 zone="" parent=-1 .* x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)' |
         Select-Object -Last 1
    $q = $r.Matches[0].Groups
    $vx = [int]$g[3].Value; $vy = [int]$g[4].Value; $vw = [int]$g[5].Value; $vh = [int]$g[6].Value
    $rx = [int]$q[1].Value; $ry = [int]$q[2].Value; $rw = [int]$q[3].Value; $rh = [int]$q[4].Value
    return [pscustomobject]@{
        Zoom = [double]$g[7].Value; Overlay = [int]$g[8].Value
        DX = ($rx + $rw / 2.0) - ($vx + $vw / 2.0)     # root center minus view center
        DY = ($ry + $rh / 2.0) - ($vy + $vh / 2.0)
        Inside = ($rx -ge $vx) -and ($ry -ge $vy) -and ($rx + $rw -le $vx + $vw) -and ($ry + $rh -le $vy + $vh)
    }
}

$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowW 1920 -WindowH 900 -AutoFit -NoOverlay
try {
    $p = Get-Placement
    $results += Report (([Math]::Abs($p.Zoom - 1.0) -lt 0.001) -and ([Math]::Abs($p.DX) -le 1.5) -and ([Math]::Abs($p.DY) -le 1.5)) `
        ("V1: Profile 1 zoom {0}, off center by {1},{2}" -f $p.Zoom, $p.DX, $p.DY)
    $results += Report ($p.Overlay -eq 0) ("V2: Overlay on entry: {0}" -f $p.Overlay)
}
finally { Stop-Editor -Ctx $ctx }

$ctx = Boot-Editor -ProfileName "Resize Test Row" -TracePath $tracePath -WindowW 1280 -WindowH 700 -AutoFit -NoOverlay
try {
    $p = Get-Placement
    $results += Report (($p.Zoom -lt 1.0) -and $p.Inside -and ([Math]::Abs($p.DX) -le 1.5) -and ([Math]::Abs($p.DY) -le 1.5)) `
        ("V3: wide strip zoom {0}, inside {1}, off center by {2},{3}" -f $p.Zoom, $p.Inside, $p.DX, $p.DY)
}
finally { Stop-Editor -Ctx $ctx }

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
