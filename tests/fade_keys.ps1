# ──────────────────────────────────────────────────────────────────────
# effects.regions.<id>.fade: read, dumped only when set, and saved exactly as read.
# No window: the app dumps every layout (GLAZELINE_PROFILE_DUMP_LOG) and, with
# GLAZELINE_SLICE3_ACTION, saves the active layout and exits.
#
# Works on a temporary copy of tests/fixtures/data (in tests/_runs). The fixture
# "Fade Keys Fixture" (profiles/fade-keys.json) sets: fade_left {side left, 48},
# fade_both {side both, 64}, fade_default {enabled false, no side}, brand {side left (kept,
# not drawn), 72}, clock fade {80} with clock shadow {24, 0.8}.
#   K1 — The fixture's dump has one line set per fade with the file's values; a fade with
#        no side reads as right, not set.
#   K2 — No other layout's dump has a zone fade (dumps without them are unchanged). The only
#        fade they may have is the clock's, carried from the format 1 clock fade keys into
#        effects.regions.clock.fade on load. The copies of the shipped layouts ("Shipped
#        ...") set fades of their own and are left out.
#   K3 — Saving the fixture writes the same fades back: same dump after a reload, and the
#        saved file has the same fade objects (enabled and width always, the default width
#        when the file had none; side only where the file had one). fade_default is off and
#        at its defaults, so it is not written: after the reload its lines are gone (the
#        count is one less) and the saved file has no fade for it.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
$scenarioName = "fade_keys"
$here = $PSScriptRoot
$exe  = (Resolve-Path (Join-Path $here "..\build\glazeline.exe")).Path
$runDir = Join-Path $here "_runs\$scenarioName"
$tmp    = Join-Path $here "_runs\${scenarioName}_data"
$results = @()
$FIXTURE      = "Fade Keys Fixture"
$FIXTURE_DUMP = "Fade_Keys_Fixture"
$FIXTURE_FILE = "fade-keys.json"
$DEFAULT_WIDTH = 96   # kDefaultFadeWidth

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

# Dumps every layout of the data folder into $dumpDir, then runs $action and exits.
function Invoke-Dump([string]$dumpDir, [string]$action) {
    if (Test-Path $dumpDir) { Remove-Item $dumpDir -Recurse -Force }
    New-Item -ItemType Directory -Path $dumpDir -Force | Out-Null
    $env:GLAZELINE_DATA_DIR          = $tmp
    $env:GLAZELINE_PROFILE_DUMP_LOG  = $dumpDir
    $env:GLAZELINE_SLICE3_ACTION     = $action
    try { & $exe | Out-Null }
    finally {
        Remove-Item env:GLAZELINE_PROFILE_DUMP_LOG -ErrorAction SilentlyContinue
        Remove-Item env:GLAZELINE_SLICE3_ACTION    -ErrorAction SilentlyContinue
    }
}

function Get-FadeLines([string]$dumpDir) {
    $f = Get-ChildItem $dumpDir -File | Where-Object { $_.BaseName -like "*$FIXTURE_DUMP*" } | Select-Object -First 1
    if (-not $f) { return @() }
    return @(Get-Content $f.FullName | Where-Object { $_ -match '^effects\.region_fade' })
}

if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $here "fixtures\data") $tmp -Recurse
New-Item -ItemType Directory -Path $runDir -Force | Out-Null
Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$FIXTURE`"}" -NoNewline
$savedDataDir = $env:GLAZELINE_DATA_DIR
try {
    $dump1 = Join-Path $runDir "dump_read"
    Invoke-Dump $dump1 "noop"
    $lines = Get-FadeLines $dump1
    $want = @(
        "effects.region_fades.count = 5",
        "effects.region_fade[brand].enabled = true",  "effects.region_fade[brand].side = left",
        "effects.region_fade[brand].side_set = true", "effects.region_fade[brand].width = 72",
        "effects.region_fade[clock].enabled = true",  "effects.region_fade[clock].side = right",
        "effects.region_fade[clock].side_set = false", "effects.region_fade[clock].width = 80",
        "effects.region_fade[fade_both].side = both",  "effects.region_fade[fade_both].width = 64",
        "effects.region_fade[fade_default].enabled = false", "effects.region_fade[fade_default].side_set = false",
        "effects.region_fade[fade_default].width = 96",
        "effects.region_fade[fade_left].side = left",  "effects.region_fade[fade_left].width = 48"
    )
    foreach ($w in $want) {
        $results += Report ($lines -contains $w) "K1: $w"
    }

    $others = @(Get-ChildItem $dump1 -File | Where-Object { $_.BaseName -notlike "*$FIXTURE_DUMP*" -and $_.BaseName -notlike "*Shipped*" })
    $leaks = @($others | Where-Object {
        @(Get-Content $_.FullName | Where-Object { $_ -match '^effects\.region_fade\[' -and $_ -notmatch '^effects\.region_fade\[clock\]' }).Count -gt 0 })
    $results += Report (($others.Count -gt 0) -and ($leaks.Count -eq 0)) `
        ("K2: {0} other layout dumps, {1} have a zone fade" -f $others.Count, $leaks.Count)

    $before = Get-Content (Join-Path $tmp "profiles\$FIXTURE_FILE") -Raw | ConvertFrom-Json
    Invoke-Dump (Join-Path $runDir "dump_save") "save_active"
    $dump2 = Join-Path $runDir "dump_reload"
    Invoke-Dump $dump2 "noop"
    $lines2 = Get-FadeLines $dump2
    $expect2 = @($lines | Where-Object { $_ -notmatch '^effects\.region_fade\[fade_default\]' } |
                 ForEach-Object { $_ -replace '^effects\.region_fades\.count = 5$', 'effects.region_fades.count = 4' })
    $results += Report (($lines2.Count -gt 0) -and (($expect2 -join "`n") -eq ($lines2 -join "`n"))) `
        "K3: the fades dump the same after a save and reload, without fade_default ($($lines2.Count) lines)"
    $after = Get-Content (Join-Path $tmp "profiles\$FIXTURE_FILE") -Raw | ConvertFrom-Json
    $results += Report ($null -eq $after.effects.regions.fade_default) "K3: fade_default (off, defaults) not written"
    foreach ($id in @("fade_left", "fade_both", "brand", "clock")) {
        # enabled and width are always written (width 96 when the file had none); side only
        # when the file had one.
        $src = $before.effects.regions.$id.fade
        $exp = [ordered]@{ enabled = $(if ($null -ne $src.enabled) { $src.enabled } else { $true }) }
        if ($null -ne $src.side) { $exp.side = $src.side }
        $exp.width = $(if ($null -ne $src.width) { $src.width } else { $DEFAULT_WIDTH })
        $a = [pscustomobject]$exp | ConvertTo-Json -Compress
        $b = $after.effects.regions.$id.fade  | ConvertTo-Json -Compress
        $results += Report ($a -eq $b) "K3: $id fade saved as read: $b"
    }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
