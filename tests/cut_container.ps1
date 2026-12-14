# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Cut a populated container.
#
# The KEY assertion for Cut: populated containers DO NOT trigger the
# Editor_ShowModal_DeleteConfirm prompt. Cut is move-like (the clipboard is the safety
# net), so confirming would be anti-convention. The mutation is identical to a confirmed
# delete, but the modal is bypassed.
#
# Strategy: select the nested column container (3 leaves — populated), fire cmd 33 (Cut).
# Assertions:
#   • cut trace fires (kind=container wasPopulated=1)
#   • copy trace fires (kind=container zonesInSlot=3 — the subtree leaves landed in the
#     clipboard)
#   • delete trace fires (kind=container wasPopulated=1 — the mutation ran)
#   • NO `modal: delete-confirm` trace (the modal was bypassed — the load-bearing
#     Cut-vs-Delete difference)
#   • Post-save dump: subtree gone (3 descendants removed), validator clean
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "cut_container"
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
$CMD_CUT  = 33
$CMD_SAVE = 9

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

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_CUT, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 300

        $v1 = Expect-Trace $tracePath "cut kind=container id='' wasPopulated=1" "V1"
        $results += $v1

        $v2 = Expect-Trace $tracePath "copy id='column' kind=container zonesInSlot=3" "V2"
        $results += $v2

        $v3 = Expect-Trace $tracePath "delete kind=container id='' wasPopulated=1 parentSelectIdx=\d+" "V3"
        $results += $v3

        # V4: the load-bearing assertion — NO confirm modal trace.
        $modalFired = $false
        foreach ($line in Get-Content $tracePath) {
            if ($line -match 'modal: delete-confirm') { $modalFired = $true; break }
        }
        $v4 = -not $modalFired
        if ($v4) { Write-Host "  V4 PASS  no 'modal: delete-confirm' trace — confirm modal bypassed (cut is move-like)" }
        else     { Write-Host "  V4 FAIL  delete-confirm modal fired during cut" }
        $results += $v4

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

    # V5: subtree fully removed (3 descendants gone) — same shape as
    # delete_container_subtree's post-mutation tree.
    $v5 = $dump -match 'containers=2 leaves=4'
    if ($v5) { Write-Host "  V5 PASS  tree containers=2 leaves=4 (subtree removed via cut mutation)" }
    else     { Write-Host "  V5 FAIL  tree shape mismatch (expected containers=2 leaves=4)" }
    $results += $v5

    # V6: validator clean.
    $v6 = $dump -match 'report: valid errors=0'
    if ($v6) { Write-Host "  V6 PASS  validator errors=0" }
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
