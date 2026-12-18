# ──────────────────────────────────────────────────────────────────────
# Every row of the left LAYOUT list draws a small glyph for what it is: the strip, a zone, a
# container, a grid, the brand or the clock.
#
# Runs on a temporary copy of assets (New-AssetsCopy) with one fixture layout added
# ("Nested Sidebar + Dashboard": a Stacked container and a grid, which only fixtures have).
# Reads the left-row test trace's icon= field (the glyph the row drew that frame); never
# saves.
#   V1 — Ticker: strip, brand, headlines (zone), clock.
#   V2 — Ticker with Alerts: strip, alerts and headlines (zones), clock.
#   V3 — Dashboard: strip, the Across container, its three zones, headlines.
#   V4 — Nested Sidebar + Dashboard: strip, brand, the Stacked container and its three
#        zones, the grid and its four zones, clock.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "left_list_icons"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()

$tmp = New-AssetsCopy -Name $scenarioName
Copy-Item (Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json") (Join-Path $tmp "profiles\nested-sidebar-dashboard.json")
$savedDataDir = $env:GLAZELINE_DATA_DIR

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
# The newest block of left-row lines, as "name=kind" strings in list order (kind "-" when the
# line has no icon field; the strip's row is named "Strip", without its size).
function Get-RowIcons {
    $blocks = @(); $cur = $null; $inBlock = $false
    foreach ($line in Get-Content $tracePath -Encoding UTF8) {
        if ($line -match 'left-row group=\w+ name="([^"]*)" selected=\d .*') {
            $name = $Matches[1]
            if ($name -like "Strip ·*") { $name = "Strip" }
            $kind = $(if ($line -match ' icon=(\w+)') { $Matches[1] } else { "-" })
            if (-not $inBlock) { $cur = New-Object System.Collections.ArrayList; $blocks += ,$cur }
            $inBlock = $true
            [void]$cur.Add("$name=$kind")
        } elseif ($line -notmatch 'left-add ') { $inBlock = $false }
    }
    if ($blocks.Count -eq 0) { return @() }
    return @($blocks[-1])
}
function Check-Layout([string]$v, [string]$profile, [string[]]$expect) {
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profile`"}" -NoNewline
    $ctx = Boot-Editor -ProfileName $profile -TracePath $tracePath -NoOverlay -DataDir $tmp
    try {
        Sync-Editor -Hwnd $ctx.Hwnd
        $got = Get-RowIcons
        $ok = ($got.Count -eq $expect.Count)
        if ($ok) { for ($i = 0; $i -lt $expect.Count; ++$i) { if ($got[$i] -ne $expect[$i]) { $ok = $false } } }
        $script:results += Report $ok ("{0}: {1}: {2}" -f $v, $profile, ($got -join ", "))
        if (-not $ok) { Write-Host ("        expected: " + ($expect -join ", ")) }
    }
    finally { Stop-Editor -Ctx $ctx }
}

try {
    Check-Layout "V1" "Ticker" @("Strip=strip", "Brand=brand", "headlines=zone", "Clock=clock")
    Check-Layout "V2" "Ticker with Alerts" @("Strip=strip", "alerts=zone", "headlines=zone", "Clock=clock")
    Check-Layout "V3" "Dashboard" @("Strip=strip", "Container · Across=container", "weather=zone",
                                     "markets=zone", "alerts=zone", "headlines=zone")
    Check-Layout "V4" "Nested Sidebar + Dashboard" @("Strip=strip", "Brand=brand", "Container · Stacked=container",
                                     "side_alerts=zone", "side_weather=zone", "side_social=zone", "Grid 2×2=grid",
                                     "main_a=zone", "main_b=zone", "main_c=zone", "main_d=zone", "Clock=clock")
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
