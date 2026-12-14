# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Add Container undo roundtrip.
#
# Mirror of add_zone_undo for cmd 31. Memento-style undo
# (Persist_CloneProfile) deep-clones the ProfileLayout tree
# including the new container's nested ProfileLayout. Ctrl+Z
# removes the addition cleanly.
#
# Structural-dump comparison (not file-hash) — the save serializer
# normalizes JSON formatting, so dump comparison is the right
# signal (layout-resolved, format-independent).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "add_container_undo"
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
$CMD_ADD_C  = 31
$CMD_UNDO   = 12
$CMD_SAVE   = 9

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

        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 250
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
        Start-Sleep -Milliseconds 400
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

$postDump = Take-StructuralDump -Label "post"
$v2 = BytesEqual $preDump $postDump
if ($v2) { Write-Host "  V2 PASS  post-undo+save structural dump matches pre-add" }
else     { Write-Host "  V2 FAIL  structural dump DIFFERS — undo did not restore exactly" }
$results += $v2

Set-Content -Path $profilePath -Value $preBackup -Encoding UTF8 -NoNewline

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1
}
