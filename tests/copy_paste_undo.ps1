# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Copy + Paste + Ctrl+Z restores pre-paste state.
#
# Tests undo: memento undo (Persist_CloneProfile deep-clone) covers paste's two-step
# mutation (zones[] insert + LayoutChild insert). Ctrl+Z restores both halves atomically.
#
# Structural-dump comparison (not file-hash) per the established pattern — save serializer
# normalizes JSON formatting.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "copy_paste_undo"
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
$CMD_COPY  = 34
$CMD_PASTE = 35
$CMD_UNDO  = 12
$CMD_SAVE  = 9

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    Start-Sleep -Milliseconds 200

    $colRectPat = 'container-rect idx=1 depth=\d+ parentIdx=0 x=(\d+) y=(\d+) w=(\d+) h=(\d+)'
    $col = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match $colRectPat) {
            $col = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    Click-At -Hwnd $ctx.Hwnd -X ($col.X + 30) -Y ($col.Y + 10)
    Start-Sleep -Milliseconds 150

    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_COPY,  [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 200
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_PASTE, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 300

    $v1 = Expect-Trace $tracePath "paste kind=leaf oldId='side_alerts' newId='new_zone_\d+'" "V1"
    $results += $v1

    # Ctrl+Z restores; Ctrl+S writes the restored state.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 250
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 400
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

$postDump = Take-StructuralDump -Label "post"
$v2 = BytesEqual $preDump $postDump
if ($v2) { Write-Host "  V2 PASS  post-undo+save structural dump matches pre-paste (both LayoutChild + ZoneConfig restored)" }
else     { Write-Host "  V2 FAIL  structural dump DIFFERS — undo did not restore exactly" }
$results += $v2

Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
