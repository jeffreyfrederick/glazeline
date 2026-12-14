# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Delete a populated container shows the confirm modal.
#
# Tests: when the selected node is a populated container (any children),
# Editor_DeleteSelected shows the Editor_ShowModal_DeleteConfirm prompt INSTEAD of mutating
# directly. Empty containers and zones continue to delete immediately (covered by
# delete_zone / delete_empty_container gates).
#
# Profile: "Nested Sidebar + Dashboard". Select the nested column (debug 1, 3 child
# leaves), fire cmd 32, and verify the modal announces itself via the trace emit without
# any mutation taking place.
#
# V-GATE PLAN:
#   V1: modal: delete-confirm trace fires with the container's name ("column") and the
#       direct-child count (3).
#   V2: NO delete kind= trace fires (mutation suppressed; modal is in front of it).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "delete_populated_confirm_appears"
$tracePath     = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"
$WM_COMMAND = 0x0111
$CMD_DELETE = 32

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    Start-Sleep -Milliseconds 200

    # Select the nested column container via tab.
    $tabPat = 'tab-rect idx=1 depth=\d+ isContainer=1 parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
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

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_DELETE, [IntPtr]0) | Out-Null
        # Pause long enough for the modal's open-tween to start AND
        # the trace emit to land, but NOT long enough for any
        # auto-mutation (which would only fire post-confirm).
        Start-Sleep -Milliseconds 200

        $v1 = Expect-Trace $tracePath "modal: delete-confirm container='column' childCount=3" "V1"
        $results += $v1

        # V2: assert NO `delete kind=` trace fired — the modal is in
        # front of the mutation, no commit yet.
        $deleteFired = $false
        foreach ($line in Get-Content $tracePath) {
            if ($line -match 'delete kind=') { $deleteFired = $true; break }
        }
        $v2 = -not $deleteFired
        if ($v2) { Write-Host "  V2 PASS  no 'delete kind=' trace — mutation gated by modal" }
        else     { Write-Host "  V2 FAIL  'delete kind=' fired before modal commit" }
        $results += $v2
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
