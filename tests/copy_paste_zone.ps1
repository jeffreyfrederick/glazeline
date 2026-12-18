# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Copy + Paste a zone.
#
# Tests: select a leaf zone, fire Copy (cmd 34), then Paste (cmd 35). The pasted leaf
# appears in the resolved target with a NEW unique id; the original leaf is intact; both
# zoneIds resolve to ZoneConfigs in zones[]; post-save the validator reports zero errors
# (the closed mapping holds by construction).
#
# Strategy: select side_alerts in the nested column (leaf at debug 2 per the committed
# baseline), Copy, then Paste — with side_alerts still selected, Add's resolver targets the
# leaf's parent (the nested column), so the pasted leaf lands as a sibling of side_alerts
# inside the column.
#
# V-GATE PLAN:
#   V1: copy trace fires with id='side_alerts' kind=leaf.
#   V2: paste trace fires with oldId='side_alerts' and a fresh newId (matching new_zone_N
#       pattern).
#   V3: post-save dump shows BOTH side_alerts AND the new zone:
#       • both as leaves in the column (parent=1)
#       • both as ZoneConfigs in zones[]
#   V4: post-save dump's validator report is mode=valid errors=0 (closed mapping holds —
#       every leaf id resolves AND every zone is referenced).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "copy_paste_zone"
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
    # Click on side_alerts (the column's top leaf at canvas y=0-72).
    $colRectPat = 'container-rect idx=1 depth=\d+ parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $col = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $colRectPat) {
            $col = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $col) {
        Write-Host "  SETUP FAIL  no container-rect for column"
        $results += $false
    } else {
        # The middle of side_alerts: clear of the brand, which sits over the strip's left edge.
        Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "side_alerts" | Out-Null

        # Copy (cmd 34).
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_COPY, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $v1 = Expect-Trace $tracePath "copy id='side_alerts' kind=leaf zonesInSlot=1" "V1"
        $results += $v1

        # Paste (cmd 35).
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_PASTE, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd

        # V2: paste trace fires. Capture the newId for V3.
        $pastePat = "paste kind=leaf oldId='side_alerts' newId='(new_zone_\d+)' selectIdx=(-?\d+)"
        $newId = $null
        $selIdx = $null
        foreach ($line in Get-Content $tracePath) {
            if ($line -match $pastePat) {
                $newId = $Matches[1]; $selIdx = [int]$Matches[2]
            }
        }
        if ($null -eq $newId) {
            Write-Host "  V2 FAIL  no paste trace"
            $results += $false
        } else {
            Write-Host "  V2 PASS  paste fired (oldId='side_alerts' newId='$newId' selIdx=$selIdx)"
            $results += $true
        }

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

try {
    $dump = Take-StructuralDump -Label "post"

    # V3: BOTH side_alerts AND the new zone present.
    $haveOriginal = ($dump -match 'zone side_alerts:') -and `
                    ($dump -match 'leaf [^\n]+ zone=side_alerts')
    $haveNew = $false
    if ($newId) {
        $haveNew = ($dump -match "zone ${newId}:") -and `
                   ($dump -match "leaf [^\n]+ zone=$newId")
    }
    if ($haveOriginal -and $haveNew) {
        Write-Host "  V3 PASS  both side_alerts and $newId present (LayoutChild + ZoneConfig pair each)"
        $results += $true
    } else {
        Write-Host "  V3 FAIL  haveOriginal=$haveOriginal haveNew=$haveNew"
        $results += $false
    }

    # V4: post-save validator passes (closed mapping holds).
    $v4 = ($dump -match 'mode: layout') -and ($dump -match 'report: valid errors=0')
    if ($v4) { Write-Host "  V4 PASS  validator: mode=layout errors=0 (closed mapping holds)" }
    else     { Write-Host "  V4 FAIL  validator did not return clean — dump header missing 'mode: layout' or 'errors=0'" }
    $results += $v4

    # V5: ROLE PRESERVATION. The pasted ZoneConfig's role must equal
    # the source's role (NOT the new id). Content binding at render_layout.cpp keys on
    # role; overwriting role would orphan the cloned zone from its content.
    #
    # Source role for side_alerts is "customer_view_alerts" (per
    # nested-sidebar-dashboard.json). Read the saved profile JSON and find the role of the
    # new zone.
    $json = Get-Content $profilePath -Raw
    $rolePat = "\{\s*`"role`":\s*`"customer_view_alerts`",\s*`"id`":\s*`"$newId`""
    $v5 = $json -match $rolePat
    if ($v5) {
        Write-Host "  V5 PASS  pasted zone's role='customer_view_alerts' preserved from source"
        $results += $true
    } else {
        Write-Host "  V5 FAIL  pasted zone's role NOT preserved (expected 'customer_view_alerts' for id='$newId')"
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
