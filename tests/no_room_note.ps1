# ──────────────────────────────────────────────────────────────────────
# Fixed sizes are exact in rows and columns; only Fill zones shrink. A Fill zone left with
# nothing gets a plain note in the status line.
#
# Works on a temporary copy of tests/fixtures/data (in tests/_runs) with three small layouts
# added; the fixtures themselves are not touched. Brand and clock are hidden in all three.
#   "No Room Exact"   row 1280: nr_a 1280 Fixed, nr_c Fill (fits exactly, nothing left).
#   "No Room Row"     row 1280: nr_a 700, nr_b 800 Fixed, nr_c Fill (220 px too many).
#   "No Room Column"  column 200 high: nr_a 120, nr_b 120 Fixed, nr_c Fill (40 px too many).
#
#   V1 — Exact: the note is "nr_c has no room."
#   V2 — Row: the note is "nr_b is cut off by 220 px. nr_c has no room."; nr_b keeps 800.
#   V3 — Column: the note is "nr_b is cut off by 40 px. nr_c has no room."; nr_a and nr_b
#        keep 120 high (a column used to shrink them to fit), nr_c is 0 high.
#   V4 — The unchanged fixture copy of Profile 3 (a row with no gap, beside the brand and
#        clock) shows no note.
#   V5 — Profile 1 (a column beside the brand and clock) says it is kept in one group
#        inside the strip.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "no_room_note"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse

function Write-Layout([string]$file, [string]$name, [int]$w, [int]$h, [string]$type,
                      [string]$sizeKey, [int[]]$fixed) {
    $children = @()
    $ids = @("nr_a", "nr_b")
    for ($i = 0; $i -lt $fixed.Count; ++$i) { $children += "{ `"zone`": `"$($ids[$i])`", `"$sizeKey`": $($fixed[$i]) }" }
    $children += '{ "zone": "nr_c", "flex": 1 }'
    $zones = @()
    foreach ($id in @($ids[0..($fixed.Count - 1)]) + @("nr_c")) {
        $zones += "{ `"role`": `"customer_view`", `"id`": `"$id`", `"layout_mode`": `"static`" }"
    }
    $json = @"
{
  "name": "$name",
  "container_width": $w,
  "container_height": $h,
  "zones": [ $($zones -join ", ") ],
  "profile_layout": { "type": "$type", "children": [ $($children -join ", ") ] },
  "chrome": { "brand": { "visible": false }, "clock": { "visible": false } }
}
"@
    Set-Content (Join-Path $tmp "profiles\$file") $json -NoNewline
}
Write-Layout "no-room-exact.json"  "No Room Exact"  1280 48  "row"    "row_width"     @(1280)
Write-Layout "no-room-row.json"    "No Room Row"    1280 48  "row"    "row_width"     @(700, 800)
Write-Layout "no-room-column.json" "No Room Column" 400  200 "column" "column_height" @(120, 120)

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

# Boots the layout, returns its last status note and its strip layout.
function Boot-Note([string]$profileName) {
    # The app reads settings.json from the data folder it was given.
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
    $ctx = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 900
    $layout = $null
    try {
        for ($t = 0; $t -lt 150; ++$t) {
            Start-Sleep -Milliseconds 20   # poll interval
            $layout = Get-StripLayout -TracePath $tracePath
            if ($layout -and $layout.Zones.Count -gt 0) { break }
        }
        Sync-Editor -Hwnd $ctx.Hwnd
    }
    finally { Stop-Editor -Ctx $ctx }
    $lines = Select-String -Path $tracePath -Pattern 'status-note text="(.*)"' |
             ForEach-Object { $_.Matches[0].Groups[1].Value }
    $note = $(if ($lines) { @($lines)[-1] } else { "" })
    return [pscustomobject]@{ Note = $note; Layout = $layout }
}
function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Find-Zone($layout, [string]$id) {
    if ($null -eq $layout) { return $null }
    return $layout.Zones | Where-Object { $_.Zone -eq $id } | Select-Object -First 1
}

try {
    $r = Boot-Note "No Room Exact"
    $results += Report ($r.Note -eq "nr_c has no room.") ("V1: exact fit note: '{0}'" -f $r.Note)

    $r = Boot-Note "No Room Row"
    $results += Report ($r.Note -eq "nr_b is cut off by 220 px. nr_c has no room.") ("V2: row note: '{0}'" -f $r.Note)
    $b = Find-Zone $r.Layout "nr_b"
    $results += Report (($null -ne $b) -and $b.W -eq 800) ("V2: nr_b keeps its width: {0}" -f $(if ($b) { $b.W } else { "missing" }))

    $r = Boot-Note "No Room Column"
    $results += Report ($r.Note -eq "nr_b is cut off by 40 px. nr_c has no room.") ("V3: column note: '{0}'" -f $r.Note)
    $a = Find-Zone $r.Layout "nr_a"; $b = Find-Zone $r.Layout "nr_b"; $c = Find-Zone $r.Layout "nr_c"
    $ok = ($null -ne $a) -and ($null -ne $b) -and ($null -ne $c) -and $a.H -eq 120 -and $b.H -eq 120 -and $c.H -eq 0
    $results += Report $ok ("V3: heights nr_a {0}, nr_b {1}, nr_c {2} (want 120, 120, 0)" -f `
        $(if ($a) { $a.H } else { "-" }), $(if ($b) { $b.H } else { "-" }), $(if ($c) { $c.H } else { "-" }))

    $r = Boot-Note "Profile 3"
    $results += Report ($r.Note -eq "") ("V4: clean layout note: '{0}'" -f $r.Note)

    $r = Boot-Note "Profile 1"
    $results += Report ($r.Note -eq "This layout is kept in one group inside the strip.") ("V5: kept-in-a-group note: '{0}'" -f $r.Note)
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
