# ───────────────────────────────────────────────────────────────────────────
# SMOKE GATE -- structural-dump comparison wrapper.
#
# Boots glazeline.exe with GLAZELINE_LAYOUT_DUMP_DIR (one-shot early-exit dump mode -- no
# window, no message loop). Compares the per-profile dump files against a checked-in
# baseline directory by SHA-256. Reports per-file PASS / FAIL / EXTRA / MISSING / DIFFER
# and exits 0/1.
#
# Cheap design (not pixel-diff). Same byte-identical-dump regression signal we used all
# session -- formalized as a scripted gate. Catches: layout structural changes, resolved
# override changes, profile-list changes. Misses: pure pixel artifacts (glyph rendering, AA
# shimmer) -- build a pixel-diff gate later only if a regression of that class actually
# slips through.
#
# USAGE:
#   ./smoke_dump.ps1 -Scenario boot_default          # diff vs baseline
#   ./smoke_dump.ps1 -Scenario boot_default -Bless   # regenerate baseline
#   ./smoke_dump.ps1 -Scenario boot_default -Data data_v2   # another fixture folder
#                                                    # (tests/fixtures/<Data>), same baseline
#
# BLESS WORKFLOW: when an intentional change shifts the dump, run with -Bless to refresh
# the baseline from the current output, then commit the new baseline alongside the source
# change. Same shape as JS/Python snapshot tests; explicit and grep-discoverable.
# ───────────────────────────────────────────────────────────────────────────

param(
    [Parameter(Mandatory=$true)] [string]$Scenario,
    [switch]$Bless,
    [string]$Data = "data"
)

$ErrorActionPreference = "Stop"
$env:GLAZELINE_DATA_DIR = Join-Path $PSScriptRoot "fixtures\$Data"
$here    = $PSScriptRoot
$exe     = (Resolve-Path (Join-Path $here "..\build\glazeline.exe")).Path
$baseDir = Join-Path $here "baselines\$Scenario"
$tempDir = Join-Path $here $(if ($Data -eq "data") { "_runs\$Scenario" } else { "_runs\${Scenario}_$Data" })

if (-not (Test-Path $exe)) {
    Write-Output "FAIL: glazeline.exe not found (run build.bat first)"
    exit 2
}

# Reset temp dir.
if (Test-Path $tempDir) { Remove-Item -Recurse -Force $tempDir }
New-Item -ItemType Directory -Path $tempDir -Force | Out-Null

# Run glazeline in early-exit dump mode. The env var triggers
# DumpAllProfilesToDir at WinMain and returns 0/2 without opening a
# window -- so this is non-blocking and reliable.
$env:GLAZELINE_LAYOUT_DUMP_DIR = $tempDir
try {
    & $exe | Out-Null
    $exitCode = $LASTEXITCODE
} finally {
    Remove-Item env:GLAZELINE_LAYOUT_DUMP_DIR -ErrorAction SilentlyContinue
}

if ($exitCode -ne 0) {
    Write-Output "FAIL: glazeline exited with code $exitCode"
    exit 2
}

$dumpFiles = @(Get-ChildItem -File -Path $tempDir | Sort-Object Name)
if ($dumpFiles.Count -eq 0) {
    Write-Output "FAIL: no dump files produced in $tempDir"
    exit 2
}

# Bless mode: copy temp → baseline; no diff.
if ($Bless) {
    if (Test-Path $baseDir) { Remove-Item -Recurse -Force $baseDir }
    New-Item -ItemType Directory -Path $baseDir -Force | Out-Null
    Copy-Item -Path (Join-Path $tempDir "*") -Destination $baseDir
    Write-Output "BLESSED: $($dumpFiles.Count) dump files copied to baselines/$Scenario/"
    Write-Output "         Commit baselines/$Scenario/ alongside the source change."
    exit 0
}

# Diff mode: compare each baseline file to its temp counterpart by hash.
if (-not (Test-Path $baseDir)) {
    Write-Output "FAIL: no baseline at baselines/$Scenario/ -- run with -Bless to create"
    exit 2
}

$baseFiles = @(Get-ChildItem -File -Path $baseDir | Sort-Object Name)
$baseNames = @($baseFiles | ForEach-Object { $_.Name })
$tempNames = @($dumpFiles | ForEach-Object { $_.Name })

$failures = 0

# File-set mismatches.
foreach ($name in $tempNames) {
    if ($baseNames -notcontains $name) {
        Write-Output "  EXTRA   $name (in run, not in baseline)"
        $failures++
    }
}
foreach ($name in $baseNames) {
    if ($tempNames -notcontains $name) {
        Write-Output "  MISSING $name (in baseline, not in run)"
        $failures++
    }
}

# Content diffs (files present in both sides). Direct .NET byte
# compare instead of Get-FileHash — keeps the gate portable across
# Windows PowerShell 5.1 stripped builds that lack Get-FileHash.
function FilesEqual([string]$a, [string]$b) {
    $fa = [System.IO.File]::ReadAllBytes($a)
    $fb = [System.IO.File]::ReadAllBytes($b)
    if ($fa.Length -ne $fb.Length) { return $false }
    for ($i = 0; $i -lt $fa.Length; ++$i) {
        if ($fa[$i] -ne $fb[$i]) { return $false }
    }
    return $true
}

foreach ($name in ($baseNames | Where-Object { $tempNames -contains $_ })) {
    if (-not (FilesEqual (Join-Path $baseDir $name) (Join-Path $tempDir $name))) {
        Write-Output "  DIFFER  $name"
        $failures++
    }
}

if ($failures -eq 0) {
    Write-Output "PASS: $Scenario -- $($baseFiles.Count) files match"
    exit 0
} else {
    Write-Output "FAIL: $Scenario -- $failures discrepancies"
    Write-Output "      Run with -Bless if the change is intentional, then commit the new baseline."
    exit 1
}
