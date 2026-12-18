# ──────────────────────────────────────────────────────────────────────
# Every line of the boot_default layout dump except the debug lines must stay the same:
# profile, window, mode, report, warning and, above all, every zone line. Used when the
# debug lines are meant to change (the compiled tree's shape) but no zone may move.
#
# Dumps the fixtures with -Exe (default build\glazeline.exe) into tests\_runs and compares
# each file with -Baseline (default tests\baselines\boot_default), ignoring lines that start
# with "debug ". Also reports how many debug lines changed, so the change can be read.
# Not part of the suite (leading underscore): a check to run before blessing.
# ──────────────────────────────────────────────────────────────────────
param(
    [string]$Exe      = (Join-Path $PSScriptRoot "..\build\glazeline.exe"),
    [string]$Baseline = (Join-Path $PSScriptRoot "baselines\boot_default")
)
$ErrorActionPreference = "Stop"

$exePath = (Resolve-Path $Exe).Path
$out = Join-Path $PSScriptRoot "_runs\dump_zone_lines_check"
if (Test-Path $out) { Remove-Item $out -Recurse -Force }
New-Item -ItemType Directory $out | Out-Null

$savedData = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = Join-Path $PSScriptRoot "fixtures\data"
$env:GLAZELINE_LAYOUT_DUMP_DIR = $out
try { & $exePath | Out-Null }
finally {
    Remove-Item env:GLAZELINE_LAYOUT_DUMP_DIR -ErrorAction SilentlyContinue
    $env:GLAZELINE_DATA_DIR = $savedData
}

$fails = 0
$files = @(Get-ChildItem $Baseline -Filter *.txt | Sort-Object Name)
$newNames = @(Get-ChildItem $out -Filter *.txt | ForEach-Object { $_.Name })
foreach ($n in $newNames) {
    if (-not (Test-Path (Join-Path $Baseline $n))) { Write-Output "  EXTRA  $n"; $fails++ }
}
foreach ($f in $files) {
    $newPath = Join-Path $out $f.Name
    if (-not (Test-Path $newPath)) { Write-Output "  MISSING  $($f.Name)"; $fails++; continue }
    $old = @(Get-Content $f.FullName)
    $new = @(Get-Content $newPath)
    $oldKeep  = @($old | Where-Object { -not $_.StartsWith("debug ") })
    $newKeep  = @($new | Where-Object { -not $_.StartsWith("debug ") })
    $oldDebug = @($old | Where-Object { $_.StartsWith("debug ") })
    $newDebug = @($new | Where-Object { $_.StartsWith("debug ") })
    $zones    = @($newKeep | Where-Object { $_.StartsWith("zone ") }).Count
    $same = ($oldKeep.Count -eq $newKeep.Count)
    if ($same) { for ($i = 0; $i -lt $oldKeep.Count; $i++) { if ($oldKeep[$i] -cne $newKeep[$i]) { $same = $false; break } } }
    $debugChanged = @(Compare-Object $oldDebug $newDebug -CaseSensitive).Count
    if ($same) {
        Write-Output ("  PASS  {0}: {1} zone lines and {2} other lines identical; debug lines {3} -> {4} ({5} differ)" -f `
            $f.Name, $zones, ($newKeep.Count - $zones), $oldDebug.Count, $newDebug.Count, $debugChanged)
    } else {
        $fails++
        Write-Output "  FAIL  $($f.Name): non-debug lines differ"
        Compare-Object $oldKeep $newKeep -CaseSensitive | ForEach-Object { Write-Output ("        {0} {1}" -f $_.SideIndicator, $_.InputObject) }
    }
}

if ($fails -eq 0) { Write-Output "PASS: dump_zone_lines_check -- $($files.Count) files, every non-debug line identical"; exit 0 }
Write-Output "FAIL: dump_zone_lines_check -- $fails file(s) differ"; exit 1
