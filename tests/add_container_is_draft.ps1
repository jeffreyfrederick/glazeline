# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Add Container respects the draft model.
#
# Mirror of add_zone_is_draft for cmd 31 (Add Container). The new
# container is an in-memory g_cfg mutation, draft-only until Ctrl+S.
#
# Force-kill bypasses WM_CLOSE's Save/Discard/Cancel modal; the
# canonical JSON stays at pre-test state.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "add_container_is_draft"
$tracePath     = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath   = Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json"
$profilePath   = [System.IO.Path]::GetFullPath($profilePath)

function FileSha($p) {
    $bytes = [System.IO.File]::ReadAllBytes($p)
    $sha   = [System.Security.Cryptography.SHA256]::Create()
    return ($sha.ComputeHash($bytes) | ForEach-Object { $_.ToString('x2') }) -join ''
}

$preHash = FileSha $profilePath

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"
$WM_COMMAND = 0x0111
$CMD_ADD_C  = 31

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
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_ADD_C, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 300

        $v1 = Expect-Trace $tracePath "add-container parent=[0-9A-Fa-f]+ newChild=[0-9A-Fa-f]+ selectIdx=(-?\d+)" "V1"
        $results += $v1
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

$postHash = FileSha $profilePath
$v2 = ($preHash -eq $postHash)
if ($v2) { Write-Host "  V2 PASS  profile JSON unchanged (sha256=$($preHash.Substring(0,12))…)" }
else     { Write-Host "  V2 FAIL  profile JSON CHANGED — add-container wrote to disk before save" }
$results += $v2

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1
}
