# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Cut + Paste a populated container restores it exactly.
#
# roundtrip: cut a populated container (3 leaves), paste; verify the subtree is restored
# with the original ids (preferredIds path) and original roles (content binding intact).
#
# Strategy: select the nested column container via tab, cut, paste. The cut deletes the
# column (column gone, 3 descendant zones gone from zones[]). The paste
# preferredIds=oldIds; since the originals are free (just deleted), all 3 ids restore
# exactly. Roles ride along via the ZoneConfig value-copy + no-role-overwrite.
#
# Pre-cut:  3 containers, 7 leaves Post-cut: 2 containers, 4 leaves (column + 3 descendants
# gone) Post-paste: 3 containers, 7 leaves (baseline restored exactly)
#
# V-GATE PLAN:
#   V1: cut trace fires (kind=container wasPopulated=1)
#   V2: paste trace fires (kind=container zoneCount=3)
#   V3: post-save dump shape: containers=3 leaves=7 (baseline)
#   V4: ALL 3 original descendant ids present (side_alerts, side_weather, side_social)
#   V5: validator errors=0
#   V6: ALL 3 original roles preserved in saved JSON
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "cut_paste_roundtrip_container"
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
$CMD_CUT   = 33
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
    Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
    Start-Sleep -Milliseconds 150

    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_CUT, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 300
    $v1 = Expect-Trace $tracePath "cut kind=container id='' wasPopulated=1" "V1"
    $results += $v1

    # After cut, the parent (root) of the deleted column is auto-
    # selected. Paste into root → cloned column lands at the end of
    # root.children (sibling of the grid). The preferredIds path
    # restores all 3 descendant zone ids since they're free.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_PASTE, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 350
    $v2 = Expect-Trace $tracePath "paste kind=container zoneCount=3" "V2"
    $results += $v2

    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 400
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

try {
    $dump = Take-StructuralDump -Label "post"

    # V3: baseline shape restored.
    $v3 = $dump -match 'containers=3 leaves=7'
    if ($v3) { Write-Host "  V3 PASS  tree containers=3 leaves=7 (baseline restored)" }
    else     { Write-Host "  V3 FAIL  tree shape mismatch (expected containers=3 leaves=7)" }
    $results += $v3

    # V4: all 3 original descendant ids restored.
    $originals = @('side_alerts','side_weather','side_social')
    $allRestored = $true
    foreach ($id in $originals) {
        $hasZone = $dump -match "zone ${id}:"
        $hasLeaf = $dump -match "leaf [^\n]+ zone=$id"
        if (-not ($hasZone -and $hasLeaf)) {
            $allRestored = $false
            Write-Host "  V4 FAIL  original '$id' not restored (hasZone=$hasZone hasLeaf=$hasLeaf)"
        }
    }
    if ($allRestored) {
        Write-Host "  V4 PASS  all 3 original descendant ids restored exactly (cut roundtrip identity)"
        $results += $true
    } else {
        $results += $false
    }

    # V5: validator clean.
    $v5 = $dump -match 'report: valid errors=0'
    if ($v5) { Write-Host "  V5 PASS  validator errors=0" }
    else     { Write-Host "  V5 FAIL  validator returned errors" }
    $results += $v5

    # V6: roles preserved for all 3 in the saved JSON.
    # Original role mappings (from nested-sidebar-dashboard.json):
    #   side_alerts → customer_view_alerts
    #   side_weather / side_social → customer_view
    $json = Get-Content $profilePath -Raw
    $rolePairs = @(
        @{ Role='customer_view_alerts'; Id='side_alerts' },
        @{ Role='customer_view';        Id='side_weather' },
        @{ Role='customer_view';        Id='side_social'  })
    $allRolesPreserved = $true
    foreach ($pair in $rolePairs) {
        $pat = "`"role`":\s*`"$($pair.Role)`",\s*`"id`":\s*`"$($pair.Id)`""
        if (-not ($json -match $pat)) {
            $allRolesPreserved = $false
            Write-Host "  V6 FAIL  role/id pair role='$($pair.Role)' id='$($pair.Id)' not found in saved JSON"
        }
    }
    if ($allRolesPreserved) {
        Write-Host "  V6 PASS  all 3 original roles preserved (content binding intact for whole subtree)"
        $results += $true
    } else {
        $results += $false
    }
}
finally {
    Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
