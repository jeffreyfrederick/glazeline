# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Delete-confirm Cancel aborts the mutation.
#
# Tests cancel path: when the user dismisses the delete-confirm modal (Esc, click outside,
# or the Cancel pill), no mutation runs. The protected populated container survives.
#
# Strategy: select populated column, fire cmd 32 (modal opens), press Esc (modal dismisses
# via dismissIdx = Cancel), wait for close-out tween + callback, then verify (a)
# result=Cancel trace fired AND (b) no delete kind= trace ever fired (mutation suppressed).
#
# Modal-default focus is Cancel (idx 1) so Enter would ALSO cancel, but Esc tests the
# dismiss-on-escape path explicitly.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "delete_populated_cancel"
$tracePath     = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"
$WM_COMMAND = 0x0111
$CMD_DELETE = 32

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    Start-Sleep -Milliseconds 200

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
        Start-Sleep -Milliseconds 200

        $v1 = Expect-Trace $tracePath "modal: delete-confirm container='column' childCount=3" "V1"
        $results += $v1

        # Dismiss via Esc.
        Press-Key -Hwnd $ctx.Hwnd -Vk $script:VK_ESCAPE
        # 260ms close-out tween + callback. Wait generously.
        Start-Sleep -Milliseconds 500

        # V2: cancel-result trace fired.
        $v2 = Expect-Trace $tracePath "modal: delete-confirm result=Cancel" "V2"
        $results += $v2

        # V3: NO delete kind= trace fired — mutation suppressed.
        $deleteFired = $false
        foreach ($line in Get-Content $tracePath) {
            if ($line -match 'delete kind=') { $deleteFired = $true; break }
        }
        $v3 = -not $deleteFired
        if ($v3) { Write-Host "  V3 PASS  no 'delete kind=' trace — mutation aborted" }
        else     { Write-Host "  V3 FAIL  'delete kind=' fired despite Cancel" }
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
