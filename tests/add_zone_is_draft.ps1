# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Add Zone respects the draft model.
#
# Tests the new node is an in-memory g_cfg mutation, draft-only until Ctrl+S. Same
# model leaf drags / container drags already follow.
#
# Profile: "Nested Sidebar + Dashboard". Add a zone, force-kill the editor without saving,
# hash the profile JSON pre- and post-run.
#
# V-GATE PLAN:
#   V1: add-zone trace fires (proves in-memory mutation happened).
#   V2: profile JSON SHA-256 unchanged (proves nothing wrote to disk).
#
# Why force-kill: WM_CLOSE opens the Save/Discard/Cancel modal when Persist_DirtyCount > 0.
# Stop-Process bypasses WndProc entirely; the canonical JSON stays at its pre-test state.
# Matches the existing container_drag_is_draft gate's pattern.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "add_zone_is_draft"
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
$CMD_ADD    = 30

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath

$results = @()

try {
    Start-Sleep -Milliseconds 200

    # Select nested column → dispatch Add Zone → DO NOT save.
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

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_ADD, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 300

        # V1: add-zone fired (in-memory mutation lands).
        $addPat = "add-zone id='[^']+' parent=[0-9A-Fa-f]+ selectIdx=(-?\d+)"
        $v1 = Expect-Trace $tracePath $addPat "V1"
        $results += $v1
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

# V2: profile JSON file unchanged after force-kill (no save).
$postHash = FileSha $profilePath
$v2 = ($preHash -eq $postHash)
if ($v2) {
    Write-Host "  V2 PASS  profile JSON unchanged (sha256=$($preHash.Substring(0,12))…)"
} else {
    Write-Host "  V2 FAIL  profile JSON CHANGED — add-zone wrote to disk before save"
    Write-Host "           pre=$($preHash.Substring(0,16))…"
    Write-Host "           post=$($postHash.Substring(0,16))…"
}
$results += $v2

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    exit 1
}
