# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Delete a populated container removes the full subtree.
#
# Tests populated-container path: deleting a container with children erases the LayoutChild
# whose unique_ptr<ProfileLayout> nested destructor recursively frees the entire subtree
# (inverse of the DnD subtree-move; mirrors how Add Container ships an empty nested but
# populated containers carry their full subtree on destruction).
#
# populated containers gate behind the Editor_ShowModal_ DeleteConfirm prompt. This gate
# navigates the modal to commit the delete (Tab moves focus from Cancel (default) to
# Delete; Enter fires), then verifies the mutation primitive's full-subtree removal.
#
# Profile: "Nested Sidebar + Dashboard". Pre-delete: 3 containers (root row + nested column
# + nested grid), 7 leaves. Select the nested column (debug 1, 3 children:
# side_alerts/weather/social) via tab-click, delete it.
#
# V-GATE PLAN:
#   V1: delete trace fires (kind=container wasPopulated=1).
#   V2: post-save dump containers count = 2 (3 - 1 = 2; only root + nested grid remain).
#   V3: post-save dump leaves count = 4 (7 - 3 = 4; main_a/b/c/d remain;
#       side_alerts/weather/social all gone with the container's subtree).
#   V4: no leaf line for side_alerts / side_weather / side_social (subtree fully removed,
#       not just the column wrapper).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "delete_container_subtree"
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
$CMD_DELETE = 32
$CMD_SAVE   = 9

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
        Write-Host "  SETUP FAIL"
        $results += $false
    } else {
        Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
        Start-Sleep -Milliseconds 150

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_DELETE, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 300

        # Press Tab to cycle focus → Delete (idx 0 — Tab forward wraps from N-1 to 0), then
        # Enter to fire.
        Press-Key -Hwnd $ctx.Hwnd -Vk $script:VK_TAB
        Start-Sleep -Milliseconds 80
        Press-Key -Hwnd $ctx.Hwnd -Vk $script:VK_RETURN
        # 260ms close-out tween + callback dispatch + ApplyFull-
        # LayoutPipeline. Generous wait so the post-tween trace
        # lands before V1 reads.
        Start-Sleep -Milliseconds 500

        $v1 = Expect-Trace $tracePath "delete kind=container id='' wasPopulated=1 parentSelectIdx=\d+" "V1"
        $results += $v1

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

    # V2: containers count dropped from 3 to 2.
    $v2 = $dump -match 'containers=2 leaves=4'
    if ($v2) { Write-Host "  V2 PASS  tree shape: containers=2 leaves=4 (subtree fully removed)" }
    else     { Write-Host "  V2 FAIL  tree shape wrong — expected containers=2 leaves=4" }
    $results += $v2

    # V3 already covered by V2's combined check. Split into a
    # specific descendant-removal check:
    $absent = @('side_alerts','side_weather','side_social')
    $allAbsent = $true
    foreach ($zid in $absent) {
        # ${zid} braces required — PowerShell parses "$zid:" as a
        # scoped variable reference (colon is the scope delimiter).
        if ($dump -match "zone ${zid}:" -or $dump -match "leaf [^\n]+ zone=$zid") {
            $allAbsent = $false
            Write-Host "  V3 FAIL  descendant '$zid' still present in dump"
        }
    }
    if ($allAbsent) {
        Write-Host "  V3 PASS  all 3 column descendants removed (side_alerts/weather/social)"
        $results += $true
    } else {
        $results += $false
    }

    # V4: also verify the kept descendants (grid's main_a/b/c/d) are
    # still present. Defensive — proves the delete didn't over-reach.
    $kept = @('main_a','main_b','main_c','main_d')
    $allKept = $true
    foreach ($zid in $kept) {
        if (-not ($dump -match "leaf [^\n]+ zone=$zid")) {
            $allKept = $false
            Write-Host "  V4 FAIL  kept zone '$zid' missing — delete over-reached"
        }
    }
    if ($allKept) {
        Write-Host "  V4 PASS  grid descendants intact (main_a/b/c/d still present)"
        $results += $true
    } else {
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
