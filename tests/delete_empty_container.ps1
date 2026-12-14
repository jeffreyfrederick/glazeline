# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Delete an empty container.
#
# Tests empty-container path: an empty container (zero children — valid intermediate state
# per the Add Container audit) deletes immediately, no confirm needed even.
#
# Strategy: Add Container into the root first (creates an empty Row at the end of
# root.children, debug index ~10), then select that new container and Delete it. The
# pre/post structural state differs only by the transient container; final state should
# match the original baseline (containers=3, leaves=7).
#
# V-GATE PLAN:
#   V1: add-container trace fires (creates the empty container).
#   V2: delete trace fires with kind=container wasPopulated=0.
#   V3: post-save dump returns to baseline shape (containers=3, leaves=7) — empty container
#       created and removed cleanly.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "delete_empty_container"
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
$CMD_ADD_C  = 31
$CMD_DELETE = 32
$CMD_SAVE   = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    Start-Sleep -Milliseconds 200

    # Select root via root tab. The root's tab idx=0 per the existing
    # nested_container_tab_select baseline.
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
        Start-Sleep -Milliseconds 300

        $v1 = Expect-Trace $tracePath "add-container parent=[0-9A-Fa-f]+ newChild=[0-9A-Fa-f]+ selectIdx=(-?\d+)" "V1"
        $results += $v1

        # The add handler auto-selects the new container. Delete it.
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_DELETE, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 300

        $v2 = Expect-Trace $tracePath "delete kind=container id='' wasPopulated=0 parentSelectIdx=\d+" "V2"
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
    # V3: tree returned to baseline shape (containers=3, leaves=7).
    $v3 = $dump -match 'tree=row containers=3 leaves=7'
    if ($v3) { Write-Host "  V3 PASS  tree back to baseline (containers=3 leaves=7)" }
    else     { Write-Host "  V3 FAIL  tree shape didn't return to baseline" }
    $results += $v3
}
finally {
    Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
