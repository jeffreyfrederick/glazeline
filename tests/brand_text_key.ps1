# ──────────────────────────────────────────────────────────────────────
# brand_text_key.ps1 -- the optional per-layout brand text, brand_chrome.text.
#
# Runs the resolved profile dump on a copy of the fixture data in which
# Profile 1 sets brand_chrome.text and no other layout does.
#
#   V1 = Profile 1's dump has "brand_chrome.text = NEWSROOM 24"
#   V2 = a layout without the key has no brand_chrome.text line (absent = the default
#        text)
#   V3 = a layout whose brand_chrome.text is an empty string dumps like one without it
#   (The structural dump that boot_default compares has no brand_chrome lines at all.)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
$scenarioName = "brand_text_key"
$exe     = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
$runDir  = Join-Path $PSScriptRoot "_runs\$scenarioName"
$dataDir = Join-Path $runDir "data"
$dumpDir = Join-Path $runDir "dump"
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
# Adds "text": <value> as the first key of a profile's brand_chrome block.
function Set-BrandText([string]$file, [string]$value) {
    $raw = Get-Content $file -Raw -Encoding UTF8
    if ($raw -notmatch '"brand_chrome"\s*:\s*\{') { throw "INFRA -- no brand_chrome in $file" }
    $raw = [regex]::Replace($raw, '("brand_chrome"\s*:\s*\{)', ('$1 "text": "' + $value + '",'), 1)
    [System.IO.File]::WriteAllText($file, $raw, (New-Object System.Text.UTF8Encoding($false)))
}

# The resolved dump (GLAZELINE_PROFILE_DUMP_LOG) carries brand_chrome; the app keeps
# running after writing it, so wait for the files and stop it.
function Get-ResolvedDump([string]$data, [string]$out) {
    New-Item -ItemType Directory -Force $out | Out-Null
    $env:GLAZELINE_DATA_DIR = $data
    $env:GLAZELINE_PROFILE_DUMP_LOG = $out
    try {
        $proc = Start-Process -FilePath $exe -PassThru
        $deadline = (Get-Date).AddSeconds(15)
        while ((Get-Date) -lt $deadline -and
               @(Get-ChildItem $out -File -ErrorAction SilentlyContinue).Count -lt 3) {
            Start-Sleep -Milliseconds 20   # poll interval
        }
        # The dumps are written before the window opens: wait for the window.
        while ((Get-Date) -lt $deadline -and -not $proc.HasExited -and $proc.MainWindowHandle -eq 0) {
            Start-Sleep -Milliseconds 20   # poll interval
            $proc.Refresh()
        }
        if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force }
    } finally {
        Remove-Item env:GLAZELINE_PROFILE_DUMP_LOG -ErrorAction SilentlyContinue
        Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue
    }
}
function Read-Dump([string]$dir, [string]$name) {
    $f = Get-ChildItem $dir -File | Where-Object { $_.Name -like "$name*" } | Select-Object -First 1
    if ($null -eq $f) { throw "INFRA -- no resolved dump for $name in $dir" }
    return Get-Content $f.FullName -Raw -Encoding UTF8
}

if (Test-Path $runDir) { Remove-Item -Recurse -Force $runDir }
$plainData = Join-Path $runDir "plain"
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $plainData -Recurse
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $dataDir -Recurse
Set-BrandText (Join-Path $dataDir "profiles\profile-1.json") "NEWSROOM 24"
Set-BrandText (Join-Path $dataDir "profiles\profile-3.json") ""

Get-ResolvedDump $plainData (Join-Path $runDir "dump_plain")
Get-ResolvedDump $dataDir   $dumpDir

$p1 = Read-Dump $dumpDir "Profile_1"
$p2 = Read-Dump $dumpDir "Profile_2"
$p3 = Read-Dump $dumpDir "Profile_3"
$p3plain = Read-Dump (Join-Path $runDir "dump_plain") "Profile_3"

$results += Report ($p1 -match '(?m)^brand_chrome\.text = NEWSROOM 24\r?$') "V1: Profile 1 dumps its brand text"
$results += Report ($p2 -notmatch 'brand_chrome\.text') "V2: a layout without the key has no brand text line"
$results += Report (($p3 -replace '(?m)^.*source.*$','') -ceq ($p3plain -replace '(?m)^.*source.*$','')) `
    "V3: an empty brand text dumps like no key"

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
exit 1
