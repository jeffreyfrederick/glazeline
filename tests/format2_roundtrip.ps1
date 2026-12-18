# ──────────────────────────────────────────────────────────────────────
# format2_roundtrip.ps1 -- layout file format 2: old -> new -> same.
# No window: the app re-saves a data folder's layouts (GLAZELINE_RESAVE_DIR, as Save writes
# them) and dumps them (GLAZELINE_LAYOUT_DUMP_DIR), each time exiting at once.
#   R1  The format 1 fixtures (tests/fixtures/data), saved in format 2 and loaded again,
#       dump the same as baselines/boot_default.
#   R2  Saving those format 2 files again writes them byte for byte.
#   R3  They are byte for byte the committed format 2 copy (tests/fixtures/data_v2).
#   R4  The committed copy dumps the same as baselines/boot_default.
#   R5  The shipped layouts (assets/profiles, format 2) save byte for byte as they are.
#   R6  What the writer leaves out: effects of a widget that is not on the strip (the brand
#       here), and a shadow or fade that is off and at its defaults; one that is off but
#       has its own values, and every background and overlay, is kept.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
$scenarioName = "format2_roundtrip"
$here   = $PSScriptRoot
$exe    = (Resolve-Path (Join-Path $here "..\build\glazeline.exe")).Path
$runDir = Join-Path $here "_runs\$scenarioName"
$base   = Join-Path $here "baselines\boot_default"
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

function Invoke-App([string]$dataDir, [string]$var, [string]$outDir) {
    if (Test-Path $outDir) { Remove-Item $outDir -Recurse -Force }
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
    $env:GLAZELINE_DATA_DIR = $dataDir
    Set-Item "env:$var" $outDir
    try { & $exe | Out-Null; return $LASTEXITCODE }
    finally { Remove-Item "env:$var" -ErrorAction SilentlyContinue }
}

# A data folder: config.json from `configFrom`, profiles from `profilesFrom`.
function New-DataDir([string]$dir, [string]$configFrom, [string]$profilesFrom) {
    if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
    New-Item -ItemType Directory -Path (Join-Path $dir "profiles") -Force | Out-Null
    Copy-Item $configFrom $dir
    Copy-Item (Join-Path $profilesFrom "*.json") (Join-Path $dir "profiles")
}

function Same-Bytes([string]$a, [string]$b) {
    if (-not (Test-Path $a) -or -not (Test-Path $b)) { return $false }
    return (Get-FileHash $a).Hash -eq (Get-FileHash $b).Hash
}

# Every file of $dirA has a byte-identical twin in $dirB (and the counts match).
function Compare-Dirs([string]$dirA, [string]$dirB) {
    $a = @(Get-ChildItem $dirA -File | Sort-Object Name)
    $b = @(Get-ChildItem $dirB -File | Sort-Object Name)
    $bad = @($a | Where-Object { -not (Same-Bytes $_.FullName (Join-Path $dirB $_.Name)) } | ForEach-Object { $_.Name })
    return [pscustomobject]@{ Ok = ($a.Count -gt 0 -and $a.Count -eq $b.Count -and $bad.Count -eq 0);
                              Count = $a.Count; Bad = ($bad -join ", ") }
}

$savedDataDir = $env:GLAZELINE_DATA_DIR
try {
    New-Item -ItemType Directory -Path $runDir -Force | Out-Null
    $fixtures = Join-Path $here "fixtures\data"
    $v2       = Join-Path $here "fixtures\data_v2"

    # R1: format 1 -> format 2 -> the same dump.
    $save1 = Join-Path $runDir "save1"
    $code = Invoke-App $fixtures "GLAZELINE_RESAVE_DIR" $save1
    $results += Report ($code -eq 0) "R1: re-save of the format 1 fixtures exits 0 ($code)"
    $data1 = Join-Path $runDir "data1"
    New-DataDir $data1 (Join-Path $fixtures "config.json") $save1
    $dump1 = Join-Path $runDir "dump1"
    $code = Invoke-App $data1 "GLAZELINE_LAYOUT_DUMP_DIR" $dump1
    $c = Compare-Dirs $base $dump1
    $results += Report (($code -eq 0) -and $c.Ok) "R1: reloaded format 2 dumps match boot_default ($($c.Count) files) $($c.Bad)"

    # R2: a second save writes the same bytes.
    $save2 = Join-Path $runDir "save2"
    Invoke-App $data1 "GLAZELINE_RESAVE_DIR" $save2 | Out-Null
    $c = Compare-Dirs $save1 $save2
    $results += Report $c.Ok "R2: second save is byte-identical ($($c.Count) files) $($c.Bad)"

    # R3: the committed format 2 copy is what the save writes.
    $c = Compare-Dirs (Join-Path $v2 "profiles") $save1
    $results += Report $c.Ok "R3: fixtures/data_v2 matches the save ($($c.Count) files) $($c.Bad)"

    # R4: the committed copy dumps the same.
    $dump2 = Join-Path $runDir "dump_v2"
    $code = Invoke-App $v2 "GLAZELINE_LAYOUT_DUMP_DIR" $dump2
    $c = Compare-Dirs $base $dump2
    $results += Report (($code -eq 0) -and $c.Ok) "R4: fixtures/data_v2 dumps match boot_default ($($c.Count) files) $($c.Bad)"

    # R5: the shipped layouts are the writer's own output.
    $assets = Join-Path $here "..\assets"
    $data3 = Join-Path $runDir "shipped"
    New-DataDir $data3 (Join-Path $assets "config.json") (Join-Path $assets "profiles")
    $save3 = Join-Path $runDir "shipped_save"
    Invoke-App $data3 "GLAZELINE_RESAVE_DIR" $save3 | Out-Null
    $c = Compare-Dirs (Join-Path $assets "profiles") $save3
    $results += Report $c.Ok "R5: shipped layouts save byte-identical ($($c.Count) files) $($c.Bad)"

    # R6: one layout with a clock but no brand.
    $data4 = Join-Path $runDir "leave_out"
    New-Item -ItemType Directory -Path (Join-Path $data4 "profiles") -Force | Out-Null
    Copy-Item (Join-Path $fixtures "config.json") $data4
    Set-Content (Join-Path $data4 "profiles\leave-out.json") @'
{ "format": 2, "name": "Leave Out",
  "strip": { "width": 1280, "height": 48, "items": [ { "zone": "a" }, { "zone": "b" }, { "widget": "clock", "width": 140 } ] },
  "zones": [ { "role": "a", "id": "a" }, { "role": "b", "id": "b" } ],
  "effects": { "regions": {
    "brand": { "shadow": { "enabled": true, "side": "right", "width": 12, "alpha": 0.95 }, "fade": { "enabled": true, "width": 40 } },
    "clock": { "shadow": { "enabled": false, "side": "right", "width": 14, "alpha": 0.95 }, "fade": { "enabled": false, "width": 96 },
               "overlay": { "enabled": false, "gradient": "#000000", "opacity": 1 } },
    "a": { "shadow": { "enabled": false, "side": "left", "width": 14, "alpha": 0.95 }, "fade": { "enabled": false, "width": 50 },
           "background": { "enabled": false, "gradient": "#202020" } },
    "b": { "shadow": { "enabled": false, "side": "right", "width": 14, "alpha": 0.95 }, "fade": { "enabled": false, "side": "right", "width": 96 } } } } }
'@ -NoNewline
    $save4 = Join-Path $runDir "leave_out_save"
    Invoke-App $data4 "GLAZELINE_RESAVE_DIR" $save4 | Out-Null
    $r = (Get-Content (Join-Path $save4 "leave-out.json") -Raw | ConvertFrom-Json).effects.regions
    $names = @($r.PSObject.Properties.Name)
    $results += Report (-not ($names -contains "brand")) "R6: no brand entry (the brand is not on the strip)"
    $results += Report (($null -ne $r.clock) -and ($null -eq $r.clock.shadow) -and ($null -eq $r.clock.fade) -and
                        ($null -ne $r.clock.overlay)) "R6: clock: off default shadow and fade left out, overlay kept"
    $results += Report (($r.a.shadow.side -eq "left") -and ($r.a.fade.width -eq 50) -and ($null -ne $r.a.background)) `
        "R6: a: off shadow (left) and fade (50) kept, background kept"
    $results += Report (-not ($names -contains "b")) "R6: b: off default shadow and fade left out, no entry"
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
