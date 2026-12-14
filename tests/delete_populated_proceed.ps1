# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Delete-confirm Delete commits the mutation.
#
# Tests commit path: when the user confirms the delete-confirm modal (Tab to move focus
# from default Cancel to Delete, then Enter), the populated container's full subtree is
# removed — same end state as direct delete, just gated through the modal.
#
# Strategy: select populated column, fire cmd 32 (modal opens), Tab → focus on Delete (idx
# 0), Enter → fires Delete with the 260ms close-out tween, then mutation runs. Verify (a)
# result= Delete trace, (b) delete kind=container wasPopulated=1 fires after the tween.
#
# Combines confirm-fires + mutation-runs in one gate; delete_ container_subtree already
# covers the post-mutation tree shape with the same Tab+Enter navigation, so this gate
# focuses on the modal callback's proper dispatch.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "delete_populated_proceed"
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

        # Default focus = Cancel (idx 1). Tab cycles 1 → 0 (Delete).
        Press-Key -Hwnd $ctx.Hwnd -Vk $script:VK_TAB
        Start-Sleep -Milliseconds 80
        Press-Key -Hwnd $ctx.Hwnd -Vk $script:VK_RETURN
        # 260ms close-out tween + callback dispatch + mutation +
        # ApplyFullLayoutPipeline.
        Start-Sleep -Milliseconds 500

        $v2 = Expect-Trace $tracePath "modal: delete-confirm result=Delete" "V2"
        $results += $v2

        $v3 = Expect-Trace $tracePath "delete kind=container id='' wasPopulated=1 parentSelectIdx=\d+" "V3"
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
