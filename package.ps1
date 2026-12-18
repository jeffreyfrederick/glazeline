# Collects a ready-to-run copy of Glazeline in build\package.
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$out = "build\package"
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory $out | Out-Null
Copy-Item build\glazeline.exe, README.md, LICENSE-MIT, LICENSE-APACHE, THIRD_PARTY_NOTICES.md $out

# Tracked files only, so local settings and logs stay out.
foreach ($file in git ls-files assets docs) {
    $target = Join-Path $out $file
    New-Item -ItemType Directory -Force (Split-Path $target) | Out-Null
    Copy-Item $file $target
}
Write-Output "Packaged in $out"
