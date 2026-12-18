# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Cut + Paste a zone restores it exactly.
#
# Tests the bug-fix + identity-preservation pair shipped:
#   • The paste handler no longer overwrites zc.role with zc.id. Without this fix, the
#     cut+paste roundtrip rendered blank because content binding (render_layout.cpp) keys
#     on role — overwriting role orphaned the cloned zone from its content.
#   • Cut populates the clipboard with wasCut=true; paste reads the flag and passes
#     preferredIds=oldIds to Editor_Make- UniqueZoneIds, which restores the original id
#     when free (which it always is immediately after a cut — the delete freed it).
#     Roundtrip identity preserved.
#
# Strategy: click side_alerts; cut (deletes it, populates slot); paste (preferredIds tries
# side_alerts → free → reused; role preserved from clone). Save, dump, JSON-grep.
#
# V-GATE PLAN:
#   V1: cut trace fires (kind=leaf id='side_alerts')
#   V2: paste trace fires (kind=leaf oldId='side_alerts' newId='side_alerts') — the SAME
#       id, because cut freed it and preferredIds-path restored it. Distinct from copy's
#       newId='new_zone_N' shape.
#   V3: post-save dump has side_alerts as both a leaf AND a ZoneConfig (the leaf is back in
#       the column where it was).
#   V4: leaves count back to 7 (baseline) — the cut subtracted, the paste added back.
#   V5: validator errors=0.
#   V6: saved JSON has the role 'customer_view_alerts' attached to the restored side_alerts
#       zone (content binding intact — the bug fix is in effect; pre-fix this would render
#       blank).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "cut_paste_roundtrip_zone"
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
$CMD_CUT   = 33
$CMD_PASTE = 35
$CMD_SAVE  = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    $colRectPat = 'container-rect idx=1 depth=\d+ parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $col = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $colRectPat) {
            $col = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    # The middle of side_alerts: clear of the brand, which sits over the strip's left edge.
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "side_alerts" | Out-Null

    # Cut.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_CUT, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $v1 = Expect-Trace $tracePath "cut kind=leaf id='side_alerts' wasPopulated=0" "V1"
    $results += $v1

    # Paste — preferredIds=oldIds (cut-source), original id is free
    # (just deleted), so paste restores side_alerts exactly.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_PASTE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd

    $v2 = Expect-Trace $tracePath "paste kind=leaf oldId='side_alerts' newId='side_alerts'" "V2"
    $results += $v2

    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

try {
    $dump = Take-StructuralDump -Label "post"

    # V3: side_alerts back in tree + zones[].
    $v3 = ($dump -match 'zone side_alerts:') -and `
          ($dump -match 'leaf [^\n]+ zone=side_alerts')
    if ($v3) { Write-Host "  V3 PASS  side_alerts restored as leaf+ZoneConfig pair" }
    else     { Write-Host "  V3 FAIL  side_alerts not restored after cut+paste" }
    $results += $v3

    # V4: leaves count back to 7.
    $v4 = $dump -match 'tree=row containers=3 leaves=7'
    if ($v4) { Write-Host "  V4 PASS  leaves=7 (baseline restored after cut+paste roundtrip)" }
    else     { Write-Host "  V4 FAIL  leaves count off — expected 7" }
    $results += $v4

    # V5: validator clean.
    $v5 = $dump -match 'report: valid errors=0'
    if ($v5) { Write-Host "  V5 PASS  validator errors=0" }
    else     { Write-Host "  V5 FAIL  validator returned errors" }
    $results += $v5

    # V6: role preserved (the bug-fix gate). The restored side_alerts
    # must have role='customer_view_alerts' — the original. Pre-fix paste overwrote role
    # with id → "side_alerts" role-wise but no content binding (no zone in content.json
    # with role='side_alerts').
    $json = Get-Content $profilePath -Raw
    $rolePat = '\{\s*"role":\s*"customer_view_alerts",\s*"id":\s*"side_alerts"'
    $v6 = $json -match $rolePat
    if ($v6) {
        Write-Host "  V6 PASS  role='customer_view_alerts' preserved (content binding intact)"
        $results += $true
    } else {
        Write-Host "  V6 FAIL  role NOT preserved — content binding would render blank"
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
