# ──────────────────────────────────────────────────────────────────────
# The version number: one place (src/version.h), shown in the About box and carried by the
# exe's version resource.
#
# The About box is a message box, so the test reads its text another way: the app writes the
# same text (AboutText() in main.cpp, the one function the About box uses) to a file when
# started with --about-out <file>, then exits with no window. The test checks that text, and
# the exe's file and product version, against the numbers in src/version.h.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "about_version"
$exe    = (Resolve-Path (Join-Path $PSScriptRoot "..\build\glazeline.exe")).Path
$header = Join-Path $PSScriptRoot "..\src\version.h"
$WAIT_MS = 10000   # the no-window run takes well under a second

$fails = 0
function Check([string]$name, [bool]$ok, [string]$detail) {
    if ($ok) { Write-Output "  PASS  $name" }
    else     { Write-Output "  FAIL  $name  ($detail)"; $script:fails++ }
}

# The version the header holds.
$version = $null
if (Test-Path $header) {
    $h = Get-Content $header -Raw
    $parts = foreach ($p in 'MAJOR', 'MINOR', 'PATCH') {
        if ($h -match "#define\s+GLAZELINE_VERSION_$p\s+(\d+)") { $Matches[1] }
    }
    if (@($parts).Count -eq 3) { $version = $parts -join '.' }
}
Check "version.h holds the version" ($null -ne $version) "no GLAZELINE_VERSION_MAJOR/MINOR/PATCH in src/version.h"
if (-not $version) { $version = "0.2.0" }   # what the rest of the checks expect for this release

# The About text, written by the app.
$runDir = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "_runs\$scenarioName"))
if (Test-Path $runDir) { Remove-Item -Recurse -Force $runDir }
New-Item -ItemType Directory -Path $runDir | Out-Null
$out = Join-Path $runDir "about.txt"

# A copy of assets, so an exe that ignores the switch and opens its window touches nothing real.
$env:GLAZELINE_DATA_DIR = New-AssetsCopy -Name $scenarioName
$proc = Start-Process -FilePath $exe -ArgumentList @('--about-out', "`"$out`"") -PassThru
$exited = $proc.WaitForExit($WAIT_MS)
if (-not $exited) { $proc.Kill(); $proc.WaitForExit() }
Check "--about-out exits with no window" $exited "still running after $WAIT_MS ms; stopped"
if ($exited) { Check "--about-out exit code 0" ($proc.ExitCode -eq 0) "exit code $($proc.ExitCode)" }

$expected = "Glazeline`n`nVersion $version`n`nA smooth, configurable news ticker for Windows."
$got = if (Test-Path $out) { [System.IO.File]::ReadAllText($out) } else { $null }
Check "About text names the version" ($got -ceq $expected) $(if ($null -eq $got) { "no file written" } else { "got: $($got -replace "`n", '\n')" })

# The exe's version resource.
$vi = (Get-Item $exe).VersionInfo
Check "FileVersion is $version"    ($vi.FileVersion -eq $version)    "got '$($vi.FileVersion)'"
Check "ProductVersion is $version" ($vi.ProductVersion -eq $version) "got '$($vi.ProductVersion)'"
Check "ProductName is Glazeline"   ($vi.ProductName -eq 'Glazeline') "got '$($vi.ProductName)'"
$numeric = "{0}.{1}.{2}" -f $vi.FileMajorPart, $vi.FileMinorPart, $vi.FileBuildPart
Check "numeric file version is $version" ($numeric -eq $version) "got $numeric"

if ($fails -gt 0) { Write-Output "FAIL: $scenarioName ($fails check(s))"; exit 1 }
Write-Output "PASS: $scenarioName"
exit 0
