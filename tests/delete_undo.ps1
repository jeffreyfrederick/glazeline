# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Delete undo roundtrip.
#
# Tests undo: deleting a leaf, then Ctrl+Z, then Ctrl+S restores the profile to its
# pre-delete state INCLUDING the zones[] ZoneConfig (memento undo deep-clones the whole
# profile, so both halves of the leaf — LayoutChild and ZoneConfig — are restored
# atomically).
#
# Structural-dump comparison (not file-hash) — save serializer normalizes JSON formatting;
# the dump is layout-resolved and format-independent (same approach add_zone_undo +
# container_drag_ undo_roundtrip established).
#
# Profile: "Nested Sidebar + Dashboard". Delete side_alerts (the nested column's first
# leaf), undo, save, dump.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "delete_undo"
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
    return [System.IO.File]::ReadAllBytes((Join-Path $tempDir "Nested_Sidebar__Dashboard.txt"))
}

function BytesEqual($a, $b) {
    if ($a.Length -ne $b.Length) { return $false }
    for ($i = 0; $i -lt $a.Length; ++$i) { if ($a[$i] -ne $b[$i]) { return $false } }
    return $true
}

$preDump = Take-StructuralDump -Label "pre"

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"
$WM_COMMAND = 0x0111
$CMD_DELETE = 32
$CMD_UNDO   = 12
$CMD_SAVE   = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {

    # Same select path as delete_zone: column container-rect → click
    # inside side_alerts.
    $colRectPat = 'container-rect idx=1 depth=\d+ parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $col = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $colRectPat) {
            $col = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $col) {
        Write-Host "  SETUP FAIL"
        $results += $false
    } else {
        # The middle of side_alerts: clear of the brand, which sits over the strip's left edge.
        Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "side_alerts" | Out-Null

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_DELETE, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd

        $v1 = Expect-Trace $tracePath "delete kind=leaf id='side_alerts'" "V1"
        $results += $v1

        # Ctrl+Z restores; Ctrl+S writes the restored state.
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

$postDump = Take-StructuralDump -Label "post"
$v2 = BytesEqual $preDump $postDump
if ($v2) { Write-Host "  V2 PASS  post-undo+save structural dump matches pre-delete (LayoutChild + ZoneConfig both restored)" }
else     { Write-Host "  V2 FAIL  structural dump DIFFERS — undo did not restore exactly" }
$results += $v2

Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
