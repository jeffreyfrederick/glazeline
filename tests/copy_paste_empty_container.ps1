# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Copy + Paste an empty container.
#
# Tests the edge case the audit called out: an empty container (zero leaves) is a valid
# clipboard state — active=true, zones=[]. Paste handles N=0 trivially (newIds vector
# empty, remap no-op).
#
# Strategy: Add an empty container into root, select it, copy, then click root tab to
# select root, paste — second empty container appended to root. Validator must accept the
# result.
#
# V-GATE PLAN:
#   V1: add-container trace fires (setup — empty container added)
#   V2: copy trace fires with kind=container zonesInSlot=0
#   V3: paste trace fires with kind=container zoneCount=0
#   V4: tree shape: containers=5 leaves=7 (3 original + 2 added)
#   V5: validator errors=0
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "copy_paste_empty_container"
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
$CMD_ADD_C = 31
$CMD_COPY  = 34
$CMD_PASTE = 35
$CMD_SAVE  = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    Start-Sleep -Milliseconds 200

    # Select root via root tab.
    $tabPat = 'tab-rect idx=0 depth=0 isContainer=1 parentIdx=-1 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $tab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat) {
            $tab = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $tab) {
        Write-Host "  SETUP FAIL  no root tab"
        $results += $false
    } else {
        Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
        Start-Sleep -Milliseconds 150

        # Add empty container into root.
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_ADD_C, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 250

        $v1 = Expect-Trace $tracePath "add-container parent=[0-9A-Fa-f]+ newChild=[0-9A-Fa-f]+ selectIdx=(-?\d+)" "V1"
        $results += $v1

        # Copy the just-added empty container (the add handler auto-selected it).
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_COPY, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 200

        $v2 = Expect-Trace $tracePath "copy id='row' kind=container zonesInSlot=0" "V2"
        $results += $v2

        # Re-select root via tab, then paste so the cloned empty container
        # lands at root (not nested inside the just-added empty container).
        Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
        Start-Sleep -Milliseconds 150

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_PASTE, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 300

        $v3 = Expect-Trace $tracePath "paste kind=container zoneCount=0 selectIdx=\d+" "V3"
        $results += $v3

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

    # V4: containers=5 leaves=7 (baseline 3+7 + 2 empties added; leaves unchanged).
    $v4 = $dump -match 'containers=5 leaves=7'
    if ($v4) { Write-Host "  V4 PASS  tree shape: containers=5 leaves=7" }
    else     { Write-Host "  V4 FAIL  tree shape mismatch (expected containers=5 leaves=7)" }
    $results += $v4

    # V5: validator errors=0.
    $v5 = ($dump -match 'mode: layout') -and ($dump -match 'report: valid errors=0')
    if ($v5) { Write-Host "  V5 PASS  validator: mode=layout errors=0" }
    else     { Write-Host "  V5 FAIL  validator did not return clean" }
    $results += $v5
}
finally {
    Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
