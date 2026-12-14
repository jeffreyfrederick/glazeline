# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Delete on root container is refused.
#
# Tests root refusal: the root ProfileLayout is identified by editChild == nullptr (same
# gate Add Zone / Add Container use for tab refusal). Deleting it would leave the profile
# without a layout — Editor_DeleteSelected emits a refusal trace and no-ops.
#
# V-GATE PLAN:
#   V1: root tab-select fires (selection lands on root, debug 0).
#   V2: delete-refused trace fires with reason=root.
#   V3: post-attempt structural dump still has root container at debug 0 (no mutation; tree
#       shape unchanged).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "delete_root_refused"
$tracePath     = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath   = Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json"
$profilePath   = [System.IO.Path]::GetFullPath($profilePath)
$exePath       = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"
$WM_COMMAND = 0x0111
$CMD_DELETE = 32

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    Start-Sleep -Milliseconds 200

    $tabPat = 'tab-rect idx=0 depth=0 isContainer=1 parentIdx=-1 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $tab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $tabPat) {
            $tab = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $tab) {
        Write-Host "  SETUP FAIL"
        $results += $false
    } else {
        Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
        Start-Sleep -Milliseconds 150

        $v1 = Expect-Trace $tracePath 'tab-select idx=0 prev=-?\d+ depth=0 isContainer=1 parentIdx=-1' "V1"
        $results += $v1

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_DELETE, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 250

        $v2 = Expect-Trace $tracePath 'delete-refused reason=root' "V2"
        $results += $v2

        # No save needed; tree is in-memory and should be unchanged.
        # Confirm by re-checking that a 'delete' trace did NOT fire
        # (only 'delete-refused' should appear).
        $deleteFired = $false
        foreach ($line in Get-Content $tracePath) {
            if ($line -match 'delete kind=') { $deleteFired = $true; break }
        }
        $v3 = -not $deleteFired
        if ($v3) { Write-Host "  V3 PASS  no mutation fired (no 'delete kind=' trace; only refused)" }
        else     { Write-Host "  V3 FAIL  'delete kind=' trace present — mutation fired despite root refusal" }
        $results += $v3
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
