# ──────────────────────────────────────────────────────────────────────
# Developer check (not in the suite): two builds read and write format 1 layout files the
# same way. No window opens.
#
# For each build, on its own copy of a data folder (tests\_runs\v1cmp_<tag>):
#   1. GLAZELINE_PROFILE_DUMP_LOG writes every profile as the app holds it after loading
#      (sizes in the file's terms, by the parent's direction).
#   2. For each profile index, GLAZELINE_SLICE3_BUMP_* makes that profile 1 px taller and
#      GLAZELINE_SLICE3_ACTION=save_all writes it back, so every file goes through the writer.
# Then the dumps and the written files of the two builds are compared byte for byte.
#
#   pwsh -NoProfile -File _v1_files_compare.ps1 -ExeA ..\build\glazeline_step0.exe `
#        -ExeB ..\build\glazeline.exe [-Data fixtures\data]
# Data defaults to tests\fixtures\data; pass a copy of assets to check the shipped layouts.
# ──────────────────────────────────────────────────────────────────────
param(
    [Parameter(Mandatory = $true)][string]$ExeA,
    [Parameter(Mandatory = $true)][string]$ExeB,
    [string]$Data = (Join-Path $PSScriptRoot "fixtures\data")
)
$ErrorActionPreference = "Stop"
$ExeA = (Resolve-Path $ExeA).Path
$ExeB = (Resolve-Path $ExeB).Path
$Data = (Resolve-Path $Data).Path

$switches = "GLAZELINE_EDITOR_MODE", "GLAZELINE_INSPECTOR_TRACE", "GLAZELINE_TRACE_LOG",
            "GLAZELINE_DEBUG_OVERLAY", "GLAZELINE_LAYOUT_DUMP_DIR", "GLAZELINE_PROFILE_DUMP_LOG",
            "GLAZELINE_SLICE3_BUMP_PROFILE", "GLAZELINE_SLICE3_BUMP_DELTA", "GLAZELINE_SLICE3_ACTION"
foreach ($v in $switches) { Remove-Item "env:$v" -ErrorAction SilentlyContinue }
$savedDataDir = $env:GLAZELINE_DATA_DIR

function New-DataCopy([string]$tag) {
    $d = Join-Path $PSScriptRoot "_runs\v1cmp_$tag"
    if (Test-Path $d) { Remove-Item -Recurse -Force $d }
    New-Item -ItemType Directory -Force $d | Out-Null
    Copy-Item (Join-Path $Data "*") $d -Recurse -Force
    Remove-Item (Join-Path $d "settings.json") -ErrorAction SilentlyContinue
    return $d
}

function Run-Build([string]$exe, [string]$tag) {
    $out = Join-Path $PSScriptRoot "_runs\v1cmp_${tag}_out"
    if (Test-Path $out) { Remove-Item -Recurse -Force $out }
    New-Item -ItemType Directory -Force (Join-Path $out "dump") | Out-Null
    New-Item -ItemType Directory -Force (Join-Path $out "saved") | Out-Null
    # 1. Profile dump (the boot goes on to the save action below, which exits before any window).
    $d = New-DataCopy $tag
    $env:GLAZELINE_DATA_DIR = $d
    $env:GLAZELINE_PROFILE_DUMP_LOG = (Join-Path $out "dump")
    $env:GLAZELINE_SLICE3_ACTION = "noop"
    & $exe | Out-Null
    Remove-Item env:GLAZELINE_PROFILE_DUMP_LOG
    $profiles = @(Get-ChildItem (Join-Path $d "profiles") -Filter *.json | Sort-Object Name)
    # 2. Save each profile once, on a fresh copy each time.
    for ($i = 0; $i -lt $profiles.Count + 2; ++$i) {
        $d = New-DataCopy $tag
        $env:GLAZELINE_DATA_DIR = $d
        $env:GLAZELINE_SLICE3_BUMP_PROFILE = "$i"
        $env:GLAZELINE_SLICE3_BUMP_DELTA = "1"
        $env:GLAZELINE_SLICE3_ACTION = "save_all"
        & $exe | Out-Null
        foreach ($f in Get-ChildItem (Join-Path $d "profiles") -Filter *.json) {
            $orig = Join-Path $Data "profiles\$($f.Name)"
            if ((Test-Path $orig) -and ((Get-FileHash $orig).Hash -eq (Get-FileHash $f.FullName).Hash)) { continue }
            Copy-Item $f.FullName (Join-Path $out "saved\$($f.Name)") -Force
        }
    }
    foreach ($v in $switches) { Remove-Item "env:$v" -ErrorAction SilentlyContinue }
    return $out
}

try {
    $a = Run-Build $ExeA "a"
    $b = Run-Build $ExeB "b"
} finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
}

$fail = 0; $n = 0
foreach ($kind in "dump", "saved") {
    $fa = @(Get-ChildItem (Join-Path $a $kind) -File | Sort-Object Name)
    $fb = @(Get-ChildItem (Join-Path $b $kind) -File | Sort-Object Name)
    $names = @($fa.Name + $fb.Name | Sort-Object -Unique)
    foreach ($name in $names) {
        ++$n
        $pa = Join-Path $a "$kind\$name"; $pb = Join-Path $b "$kind\$name"
        if (-not (Test-Path $pa) -or -not (Test-Path $pb)) { Write-Output "MISSING $kind\$name"; ++$fail; continue }
        if ((Get-FileHash $pa).Hash -ne (Get-FileHash $pb).Hash) { Write-Output "DIFFER  $kind\$name"; ++$fail }
    }
    Write-Output ("{0}: {1} files" -f $kind, $names.Count)
}
if ($fail -eq 0) { Write-Output "PASS: $n files identical"; exit 0 }
Write-Output "FAIL: $fail of $n files differ"; exit 1
