# ──────────────────────────────────────────────────────────────────────
# Brand logo from the inspector (phase 2b).
#
# Select the brand; the inspector shows its Width and LOGO. GLAZELINE_TEST_LOGO_PATH points
# Replace logo... at one source file instead of a dialog; the test rewrites that file between
# clicks.
#   V1 — Replace logo... copies the file into assets/images and the logo path names it.
#   V2 — Replace with a different file of the same name: the copy gets "-2", the first
#        copy is unchanged.
#   V3 — Replace with a file identical to the first: that copy is reused, no "-3".
#   V4 — Remove clears the path; both copies are still there.
#   V5 — Undo brings the last path back.
#   V6 — Typing a width into Width and pressing Enter stores that width.
#
# Runs on a temporary copy of tests/fixtures/data. Logos are copied into the real
# assets/images (that is where the app reads them), under a name unique to this run, and
# removed at the end. Never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "brand_logo_replace"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$WM_COMMAND = 0x0111
$CMD_UNDO = 12
$typedWidth = 150

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-ChromeRect([string]$which) {
    $pat = "chrome-rect which=$which stored=(\d+) selected=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pat) { $m = $Matches.Clone() } }
    if ($null -eq $m) { throw "no chrome-rect for $which" }
    return [pscustomobject]@{ Stored = [int]$m[1]; Selected = [int]$m[2]; X = [int]$m[3];
                              Y = [int]$m[4]; W = [int]$m[5]; H = [int]$m[6] }
}
function Get-Button([string]$label) {
    $pat = 'inspector-button label="' + [regex]::Escape($label) + '" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pat) { $m = $Matches.Clone() } }
    if ($null -eq $m) { throw "no inspector-button for '$label'" }
    return @{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
}
function Get-LastTraceValue([string]$pattern) {
    $t = Select-String -Path $tracePath -Pattern $pattern | Select-Object -Last 1
    if ($t) { return $t.Matches[0].Groups[1].Value } else { return $null }
}
function Same-Bytes([string]$a, [string]$b) {
    if (-not (Test-Path $a) -or -not (Test-Path $b)) { return $false }
    $x = [System.IO.File]::ReadAllBytes($a); $y = [System.IO.File]::ReadAllBytes($b)
    if ($x.Length -ne $y.Length) { return $false }
    for ($i = 0; $i -lt $x.Length; ++$i) { if ($x[$i] -ne $y[$i]) { return $false } }
    return $true
}
function New-Png([string]$path, [System.Drawing.Color]$color) {
    $bmp = New-Object System.Drawing.Bitmap 16, 16
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    try { $g.Clear($color); $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png) }
    finally { $g.Dispose(); $bmp.Dispose() }
}
function Click-Center($ctx, $r) {
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}

# Temporary data folder, so the fixtures are never touched.
$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"Profile 1`"}" -NoNewline
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

# Source logos: A and B differ; the hooked source file is rewritten with one or the other.
$srcDir = Join-Path $PSScriptRoot "_runs\${scenarioName}_src"
if (Test-Path $srcDir) { Remove-Item $srcDir -Recurse -Force }
New-Item -ItemType Directory -Path $srcDir -Force | Out-Null
$base = "gzl-logo-test-$PID"
$pngA = Join-Path $srcDir "a.png"
$pngB = Join-Path $srcDir "b.png"
New-Png $pngA ([System.Drawing.Color]::FromArgb(255, 200, 30, 40))
New-Png $pngB ([System.Drawing.Color]::FromArgb(255, 30, 120, 220))
$srcLogo = Join-Path $srcDir "$base.png"
Copy-Item $pngA $srcLogo -Force
$env:GLAZELINE_TEST_LOGO_PATH = $srcLogo

$imagesDir = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..\assets\images"))
$copy1 = Join-Path $imagesDir "$base.png"
$copy2 = Join-Path $imagesDir "$base-2.png"
$copy3 = Join-Path $imagesDir "$base-3.png"
$path1 = "assets/images/$base.png"
$path2 = "assets/images/$base-2.png"
$imagesDirExisted = Test-Path $imagesDir

try {
    $ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowW 1920 -WindowH 900
    try {
        Click-Center $ctx (Get-ChromeRect "brand")

        # V1
        Click-Center $ctx (Get-Button "Replace logo...")
        $p1 = Get-LastTraceValue 'logo-path path="([^"]*)"'
        $results += Report (($p1 -eq $path1) -and (Same-Bytes $copy1 $pngA)) `
            ("V1: Replace: path '{0}', copied {1}" -f $p1, (Test-Path $copy1))

        # V2
        Copy-Item $pngB $srcLogo -Force
        Click-Center $ctx (Get-Button "Replace logo...")
        $p2 = Get-LastTraceValue 'logo-path path="([^"]*)"'
        $results += Report (($p2 -eq $path2) -and (Same-Bytes $copy1 $pngA) -and (Same-Bytes $copy2 $pngB)) `
            ("V2: different file, same name: path '{0}', first copy unchanged {1}" -f $p2, (Same-Bytes $copy1 $pngA))

        # V3
        Copy-Item $pngA $srcLogo -Force
        Click-Center $ctx (Get-Button "Replace logo...")
        $p3 = Get-LastTraceValue 'logo-path path="([^"]*)"'
        $results += Report (($p3 -eq $path1) -and -not (Test-Path $copy3)) `
            ("V3: identical file: path '{0}', '-3' made {1}" -f $p3, (Test-Path $copy3))

        # V4
        Click-Center $ctx (Get-Button "Remove")
        $p4 = Get-LastTraceValue 'logo-path path="([^"]*)"'
        $results += Report (($p4 -eq "") -and (Test-Path $copy1) -and (Test-Path $copy2)) `
            ("V4: Remove: path '{0}', files kept {1}/{2}" -f $p4, (Test-Path $copy1), (Test-Path $copy2))

        # V5
        [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
        Sync-Editor -Hwnd $ctx.Hwnd
        $p5 = Get-LastTraceValue 'logo-current path="([^"]*)"'
        $results += Report ($p5 -eq $path1) ("V5: Undo: path '{0}'" -f $p5)

        # V6 — clear the field, type the width, press Enter. The brand is still selected
        # (a second click on it would select the zone underneath).
        if ((Get-ChromeRect "brand").Selected -ne 1) { Click-Center $ctx (Get-ChromeRect "brand") }
        $f = Get-FieldRect -TracePath $tracePath -FieldId "ChromeWidth" -Zone "brand"
        if ($null -eq $f) { throw "no field-rect for ChromeWidth" }
        Click-Field -Hwnd $ctx.Hwnd -Rect $f
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_END
        for ($i = 0; $i -lt 8; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
        Type-Text -Hwnd $ctx.Hwnd -Text "$typedWidth"
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
        Sync-Editor -Hwnd $ctx.Hwnd
        $b6 = Get-ChromeRect "brand"
        $results += Report (($b6.Stored -eq $typedWidth) -and ($b6.Selected -eq 1)) `
            ("V6: typed width {0}: stored {1}, selected {2}" -f $typedWidth, $b6.Stored, $b6.Selected)
    }
    finally { Stop-Editor -Ctx $ctx }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item env:GLAZELINE_TEST_LOGO_PATH -ErrorAction SilentlyContinue
    # The app may still hold the logo open for a moment after it is stopped: wait for it to
    # exit, then retry, so no gzl-logo-test file is left in assets/images.
    if ($ctx -and $ctx.Process) { $ctx.Process.WaitForExit(3000) | Out-Null }
    foreach ($f in @($copy1, $copy2, $copy3)) {
        for ($i = 0; $i -lt 20 -and (Test-Path $f); ++$i) {
            Remove-Item $f -Force -ErrorAction SilentlyContinue
            if (Test-Path $f) { Start-Sleep -Milliseconds 100 }   # retry interval
        }
        if (Test-Path $f) { Write-Output "WARNING: could not delete $f" }
    }
    if (-not $imagesDirExisted -and (Test-Path $imagesDir) -and
        -not (Get-ChildItem -Force $imagesDir)) { Remove-Item $imagesDir -Force }
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item $srcDir -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
