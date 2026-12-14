# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Copy + Paste a populated container.
#
# Tests: deep-clone a container subtree, mint N fresh ids for descendant leaves, apply the
# old→new map to BOTH halves of the clone (leaf zoneId fields via the subtree walker AND
# ZoneConfig ids in the vector). The closed-mapping invariant must hold by construction —
# the validator's bidirectional check passes on save.
#
# Profile: "Nested Sidebar + Dashboard". The nested column container (debug 1) has 3 leaves
# (side_alerts, side_weather, side_social). Select it via tab → Copy. Then Paste — Add's
# resolver targets the selected container, so the cloned column lands INSIDE the original
# column (nested copy).
#
# Pre-paste:
#   3 containers (root row + nested column + nested grid)
#   7 leaves (3 in column + 4 in grid)
# Post-paste:
#   4 containers (added: pasted clone of column)
#   10 leaves (3 originals + 3 fresh-id clones + 4 grid unchanged)
#
# V-GATE PLAN:
#   V1: copy trace fires with kind=container zonesInSlot=3
#   V2: paste trace fires with kind=container zoneCount=3
#   V3: tree shape: containers=4 leaves=10 (subtree intact, N=3)
#   V4: 3 fresh ids (new_zone_1/2/3) each present as both leaf AND ZoneConfig
#   V5: original side_alerts/weather/social still present in tree AND in zones[] (original
#       subtree intact)
#   V6: validator errors=0 (closed mapping holds by construction)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "copy_paste_container"
$tracePath     = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath   = Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json"
$profilePath   = [System.IO.Path]::GetFullPath($profilePath)
$exePath       = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
$preBackup     = Get-Content -Path $profilePath -Raw -Encoding UTF8

function Take-StructuralDump {
    param([string]$Label)
    $tempDir = Join-Path $PSScriptRoot "_runs\${scenarioName}_dump_$Label"
    if (Test-Path $tempDir) { Remove-Item -Recurse -Force $tempDir }
    New-Item -ItemType Directory -Path $tempDir -Force | Out-Null
    $env:GLAZELINE_LAYOUT_DUMP_DIR = $tempDir
    try { & $exePath | Out-Null; if ($LASTEXITCODE -ne 0) { throw "dump exit $LASTEXITCODE" } }
    finally { Remove-Item env:GLAZELINE_LAYOUT_DUMP_DIR -ErrorAction SilentlyContinue }
    return Get-Content (Join-Path $tempDir "Nested_Sidebar__Dashboard.txt") -Raw -Encoding UTF8
}

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"
$WM_COMMAND = 0x0111
$CMD_COPY  = 34
$CMD_PASTE = 35
$CMD_SAVE  = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    Start-Sleep -Milliseconds 200

    # Select nested column container via tab.
    $tabPat = 'tab-rect idx=1 depth=\d+ isContainer=1 parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $tab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat) {
            $tab = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $tab) {
        Write-Host "  SETUP FAIL  no tab-rect idx=1"
        $results += $false
    } else {
        Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
        Start-Sleep -Milliseconds 150

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_COPY, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 200

        $v1 = Expect-Trace $tracePath "copy id='column' kind=container zonesInSlot=3" "V1"
        $results += $v1

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_PASTE, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 300

        $v2 = Expect-Trace $tracePath "paste kind=container zoneCount=3 selectIdx=\d+" "V2"
        $results += $v2

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 400
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

try {
    $dump = Take-StructuralDump -Label "post"

    # V3: tree shape — containers=4 leaves=10.
    $v3 = $dump -match 'containers=4 leaves=10'
    if ($v3) { Write-Host "  V3 PASS  tree shape: containers=4 leaves=10" }
    else     { Write-Host "  V3 FAIL  tree shape mismatch (expected containers=4 leaves=10)" }
    $results += $v3

    # V4: 3 fresh ids (new_zone_1/2/3) present as leaf AND ZoneConfig.
    $freshIds = @('new_zone_1','new_zone_2','new_zone_3')
    $allFresh = $true
    foreach ($id in $freshIds) {
        # ${id} braces required — PowerShell parses "$id:" as scoped ref.
        $hasZone = $dump -match "zone ${id}:"
        $hasLeaf = $dump -match "leaf [^\n]+ zone=$id"
        if (-not ($hasZone -and $hasLeaf)) {
            $allFresh = $false
            Write-Host "  V4 FAIL  $id missing: hasZone=$hasZone hasLeaf=$hasLeaf"
        }
    }
    if ($allFresh) {
        Write-Host "  V4 PASS  all 3 fresh ids (new_zone_1/2/3) present as leaf+ZoneConfig pairs"
        $results += $true
    } else {
        $results += $false
    }

    # V5: original side_alerts/weather/social still intact.
    $originals = @('side_alerts','side_weather','side_social')
    $allOriginal = $true
    foreach ($id in $originals) {
        $hasZone = $dump -match "zone ${id}:"
        $hasLeaf = $dump -match "leaf [^\n]+ zone=$id"
        if (-not ($hasZone -and $hasLeaf)) {
            $allOriginal = $false
            Write-Host "  V5 FAIL  original '$id' missing post-paste"
        }
    }
    if ($allOriginal) {
        Write-Host "  V5 PASS  originals (side_alerts/weather/social) intact"
        $results += $true
    } else {
        $results += $false
    }

    # V6: validator errors=0.
    $v6 = ($dump -match 'mode: layout') -and ($dump -match 'report: valid errors=0')
    if ($v6) { Write-Host "  V6 PASS  validator: mode=layout errors=0 (closed mapping holds)" }
    else     { Write-Host "  V6 FAIL  validator did not return clean" }
    $results += $v6
}
finally {
    Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
