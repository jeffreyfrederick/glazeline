# ──────────────────────────────────────────────────────────────────────
# read_only_layout.ps1 -- an older (format 1) layout whose profile_layout can't be read opens
# read-only: a banner says why, edits are refused, and Save never writes the file.
#
# Works on a temporary copy of tests/fixtures/data (tests/_runs/read_only_layout_data) with
# one layout added, "Read Only Fixture": a format 1 file with a brand and a clock whose
# profile_layout names a zone it doesn't have.
#   V1  the banner is up: "This layout can't be edited or saved: its layout section can't be
#       read (<the parse error>). Fix the file by hand or start a new layout."
#   V2  Add zone (menu command) is refused
#   V3  the brand selected, Delete is refused; the brand stays on the strip
#   V4  typing a brand width in the panel is put back (refused at commit); the width is
#       unchanged and the banner still gives the reason
#   V5  Save writes nothing: the trace says so and the file is byte for byte the same
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "read_only_layout"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$VK_RETURN = 0x0D; $VK_BACK = 0x08; $VK_END = 0x23; $VK_DELETE = 0x2E
$WM_COMMAND = 0x0111; $CMD_SAVE = 9; $CMD_ADD_ZONE = 30
$profileName = "Read Only Fixture"

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
$layoutPath = Join-Path $tmp "profiles\read-only.json"
Set-Content $layoutPath @'
{
  "name": "Read Only Fixture",
  "container_width": 1280,
  "container_height": 48,
  "brand": { "width": 168 },
  "clock": { "width": 140 },
  "zones": [ { "role": "headlines", "id": "headlines" } ],
  "profile_layout": { "type": "row", "children": [ { "zone": "nope", "flex": 1 } ] }
}
'@ -NoNewline
$hashBefore = (Get-FileHash $layoutPath).Hash

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Count-Trace([string]$pattern) {
    return @(Get-Content $tracePath | Where-Object { $_ -match $pattern }).Count
}
function Chrome-Rect([string]$which) {
    $r = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match "chrome-rect which=$which stored=\d+ selected=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)") {
            $r = @{ Sel = [int]$Matches[1]; X = [int]$Matches[2]; Y = [int]$Matches[3]; W = [int]$Matches[4]; H = [int]$Matches[5] }
        }
    }
    return $r
}
function Post-Command([int]$cmd) {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}

try {
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"$profileName`"}" -NoNewline
    $ctx = Boot-Editor -ProfileName $profileName -TracePath $tracePath -WindowW 1920 -WindowH 1000 -AutoFit -NoOverlay
    try {
        # V1
        $results += Expect-Trace $tracePath ('\[editor\] read-only banner text="This layout can''t be edited or saved: ' +
            'its layout section can''t be read \(.*nope.*\)\. Fix the file by hand or start a new layout\." x=\d+ y=\d+ w=\d+ h=\d+') "V1"

        # V2
        $before = Count-Trace 'read-only refused what=add-zone'
        Post-Command $CMD_ADD_ZONE
        $results += Report ((Count-Trace 'read-only refused what=add-zone') -eq $before + 1) "V2: Add zone refused"

        # V3
        $b = Chrome-Rect "brand"
        if ($null -eq $b -or $b.W -le 0) { throw "INFRA -- no brand on the strip" }
        Click-At -Hwnd $ctx.Hwnd -X ($b.X + [int]($b.W / 2)) -Y ($b.Y + [int]($b.H / 2))
        Sync-Editor -Hwnd $ctx.Hwnd
        $results += Report ((Chrome-Rect "brand").Sel -eq 1) "V3a: the brand is selected"
        $before = Count-Trace 'read-only refused what=(widget-)?delete'
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DELETE
        Sync-Editor -Hwnd $ctx.Hwnd
        $results += Report ((Count-Trace 'read-only refused what=(widget-)?delete') -eq $before + 1) "V3b: Delete refused"
        $results += Report ((Chrome-Rect "brand").W -eq $b.W) "V3c: the brand is still on the strip ($((Chrome-Rect 'brand').W) px)"

        # V4
        $f = Get-FieldRect -TracePath $tracePath -FieldId "ChromeWidth" -Zone "brand"
        if ($null -eq $f) { throw "INFRA -- no brand width field" }
        $before = Count-Trace 'read-only refused what=commit'
        Click-Field -Hwnd $ctx.Hwnd -Rect $f
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_END
        for ($i = 0; $i -lt 8; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
        Type-Text -Hwnd $ctx.Hwnd -Text "220"
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
        Sync-Editor -Hwnd $ctx.Hwnd
        $results += Report ((Count-Trace 'read-only refused what=commit') -eq $before + 1) "V4a: the width edit is put back"
        $results += Report ((Chrome-Rect "brand").W -eq $b.W) "V4b: the brand keeps its width ($((Chrome-Rect 'brand').W) px)"
        $last = @(Get-Content $tracePath | Where-Object { $_ -match 'read-only banner text=' })[-1]
        $results += Report ($last -match "unknown zone id 'nope'") "V4c: the banner still gives the reason after the edit is put back"

        # V5
        $before = Count-Trace "persist: '$profileName' is read-only; not saved"
        Post-Command $CMD_SAVE
        $results += Report ((Count-Trace "persist: '$profileName' is read-only; not saved") -eq $before + 1) "V5a: Save says it is read-only"
        $results += Report ((Get-FileHash $layoutPath).Hash -eq $hashBefore) "V5b: the file is unchanged"
        $results += Report (-not (Test-Path "$layoutPath.tmp")) "V5c: no temporary file left"
    }
    finally { Stop-Editor -Ctx $ctx }
    $results += Report ((Get-FileHash $layoutPath).Hash -eq $hashBefore) "V5d: the file is unchanged after closing"
}
finally {
    if ($null -ne $savedDataDir) { $env:GLAZELINE_DATA_DIR = $savedDataDir }
    else { Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue }
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
