# ──────────────────────────────────────────────────────────────────────
# Deleting a widget: the Delete key takes the brand or clock off the strip, with its settings,
# as one undo step (decision 6); Undo brings it back with every setting and selects it again;
# the Add section puts it back with a fresh look. Deleting the brand never deletes its logo
# file.
#
# Runs on a temporary copy of tests/fixtures/data with one layout added ("Widget Delete
# Fixture": a row of two zones, brand 168 wide with the text NEWSROOM and a logo, clock 140
# wide). The logo is a small PNG written to assets/images under a name unique to this run and
# removed at the end. Reads the widget-strip, chrome-rect, selection-tag and left-row /
# left-add test traces; never saves.
#   V1 — Click the brand, press Delete: off the strip (chrome.brand.visible false), not
#        listed under Widgets, Add shows Brand.
#   V2 — Undo: back on the strip and selected; text, width and logo path unchanged.
#   V3 — Redo: off again; Undo again: back.
#   V4 — Same for the clock: Delete takes it off, Add shows Clock; Undo brings it back
#        selected with its width.
#   V5 — Delete the brand, then the Add section's Brand: back and selected, without the old
#        text and logo (its settings went with the delete).
#   V7 — Two Undos (the re-add, the delete) bring back the old text and logo, and the top bar
#        says Saved (the layout matches its file).
#   V6 — The logo file still exists.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "widget_delete_undo"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$WM_COMMAND = 0x0111
$CMD_UNDO = 12
$CMD_REDO = 13

$imagesDir = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..\assets\images"))
$imagesDirExisted = Test-Path $imagesDir
$logoName = "gzl-widget-test-$PID.png"
$logoFile = Join-Path $imagesDir $logoName
$logoPath = "assets/images/$logoName"
if (-not $imagesDirExisted) { New-Item -ItemType Directory -Path $imagesDir -Force | Out-Null }
$bmp = New-Object System.Drawing.Bitmap 16, 16
$g = [System.Drawing.Graphics]::FromImage($bmp)
try { $g.Clear([System.Drawing.Color]::FromArgb(255, 200, 30, 40)); $bmp.Save($logoFile, [System.Drawing.Imaging.ImageFormat]::Png) }
finally { $g.Dispose(); $bmp.Dispose() }

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
Set-Content (Join-Path $tmp "profiles\widget-delete.json") @"
{
  "name": "Widget Delete Fixture",
  "container_width": 1280,
  "container_height": 48,
  "brand": { "width": 168 },
  "clock": { "width": 140 },
  "zones": [
    { "role": "customer_view", "id": "wd_a", "layout_mode": "static" },
    { "role": "customer_view", "id": "wd_b", "layout_mode": "static" }
  ],
  "profile_layout": { "type": "row", "children": [ { "zone": "wd_a", "row_width": 300 }, { "zone": "wd_b", "flex": 1 } ] },
  "brand_chrome": { "text": "NEWSROOM", "image": { "path": "$logoPath", "width": 0, "alignment": "center" } }
}
"@ -NoNewline
Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"Widget Delete Fixture`"}" -NoNewline
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Get-WidgetState([string]$which) {
    $t = Select-String -Path $tracePath -Encoding UTF8 -Pattern "widget-strip which=$which on_strip=(\d) stored=(\d+) text=`"([^`"]*)`" logo=`"([^`"]*)`"" |
         Select-Object -Last 1
    if (-not $t) { return $null }
    $g = $t.Matches[0].Groups
    return @{ OnStrip = [int]$g[1].Value; Stored = [int]$g[2].Value; Text = $g[3].Value; Logo = $g[4].Value }
}
function Get-ChromeRect([string]$which) {
    $t = Select-String -Path $tracePath -Pattern "chrome-rect which=$which stored=(\d+) selected=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)" |
         Select-Object -Last 1
    if (-not $t) { throw "no chrome-rect for $which" }
    $g = $t.Matches[0].Groups
    return @{ Selected = [int]$g[2].Value; X = [int]$g[3].Value; Y = [int]$g[4].Value; W = [int]$g[5].Value; H = [int]$g[6].Value }
}
# Names in the newest left-row (widgets) block and left-add block.
function Get-LeftLists {
    $widgets = @(); $add = @(); $curW = @(); $curA = @(); $inBlock = $false; $sawAdd = $false
    foreach ($line in Get-Content $tracePath -Encoding UTF8) {
        $isRow = $line -match 'left-row group=(\w+) name="([^"]*)"'
        $rm = $Matches
        $isAdd = (-not $isRow) -and ($line -match 'left-add label="([^"]*)"')
        $am = $Matches
        if ($isRow -or $isAdd) {
            if (-not $inBlock -or ($isRow -and $sawAdd)) { $curW = @(); $curA = @(); $sawAdd = $false }
            $inBlock = $true
            if ($isRow) { if ($rm[1] -eq "widgets") { $curW += $rm[2] } }
            else { $sawAdd = $true; $curA += $am[1] }
            $widgets = $curW; $add = $curA
        } else { $inBlock = $false }
    }
    return @{ Widgets = ($widgets -join ","); Add = ($add -join ",") }
}
function Get-AddRect([string]$label) {
    $t = Select-String -Path $tracePath -Encoding UTF8 -Pattern ('left-add label="' + $label + '" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') |
         Select-Object -Last 1
    if (-not $t) { return $null }
    $g = $t.Matches[0].Groups
    return @{ X = [int]$g[1].Value; Y = [int]$g[2].Value; W = [int]$g[3].Value; H = [int]$g[4].Value }
}
function Get-LastTag {
    $t = Select-String -Path $tracePath -Encoding UTF8 -Pattern 'selection-tag text="([^"]*)"' | Select-Object -Last 1
    if ($t) { return $t.Matches[0].Groups[1].Value } else { return "" }
}
function Click-Center($r) {
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Send-Cmd([int]$cmd) {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Same-Settings($a, $b) {
    return ($null -ne $a) -and ($null -ne $b) -and $a.Stored -eq $b.Stored -and $a.Text -eq $b.Text -and $a.Logo -eq $b.Logo
}

try {
    $ctx = Boot-Editor -ProfileName "Widget Delete Fixture" -TracePath $tracePath -WindowW 1920 -WindowH 900
    try {
        $brand0 = Get-WidgetState "brand"
        $clock0 = Get-WidgetState "clock"
        if ($null -eq $brand0 -or $brand0.OnStrip -ne 1 -or $brand0.Text -ne "NEWSROOM" -or $brand0.Logo -ne $logoPath) {
            throw "INFRA -- brand not set up: $($brand0 | Out-String)"
        }

        # V1
        Click-Center (Get-ChromeRect "brand")
        $sel = (Get-ChromeRect "brand").Selected
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DELETE
        Sync-Editor -Hwnd $ctx.Hwnd
        $st = Get-WidgetState "brand"; $cr = Get-ChromeRect "brand"; $ll = Get-LeftLists
        $ok = $sel -eq 1 -and $st.OnStrip -eq 0 -and $cr.W -eq 0 -and $ll.Widgets -eq "Clock" -and
              $ll.Add -eq "Zone,Container,Brand"
        $results += Report $ok ("V1: Delete: selected first {0}; on strip {1}, w {2}; widgets '{3}', add '{4}'" -f `
            $sel, $st.OnStrip, $cr.W, $ll.Widgets, $ll.Add)

        # V2
        Send-Cmd $CMD_UNDO
        $st = Get-WidgetState "brand"; $cr = Get-ChromeRect "brand"; $ll = Get-LeftLists
        $ok = $st.OnStrip -eq 1 -and $cr.W -gt 0 -and $cr.Selected -eq 1 -and (Same-Settings $st $brand0) -and
              $ll.Widgets -eq "Brand,Clock" -and (Get-LastTag) -eq "Brand · widget"
        $results += Report $ok ("V2: Undo: on strip {0}, selected {1}, stored {2}, text '{3}', logo '{4}', tag '{5}'" -f `
            $st.OnStrip, $cr.Selected, $st.Stored, $st.Text, $st.Logo, (Get-LastTag))

        # V3
        Send-Cmd $CMD_REDO
        $off = (Get-WidgetState "brand").OnStrip -eq 0 -and (Get-ChromeRect "brand").Selected -eq 0
        Send-Cmd $CMD_UNDO
        $st = Get-WidgetState "brand"
        $back = $st.OnStrip -eq 1 -and (Get-ChromeRect "brand").Selected -eq 1 -and (Same-Settings $st $brand0)
        $results += Report ($off -and $back) ("V3: Redo takes it off {0}; Undo brings it back {1}" -f $off, $back)

        # V4
        Click-Center (Get-ChromeRect "clock")
        $sel = (Get-ChromeRect "clock").Selected
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DELETE
        Sync-Editor -Hwnd $ctx.Hwnd
        $st = Get-WidgetState "clock"; $ll = Get-LeftLists
        $gone = $sel -eq 1 -and $st.OnStrip -eq 0 -and (Get-ChromeRect "clock").W -eq 0 -and
                $ll.Widgets -eq "Brand" -and $ll.Add -eq "Zone,Container,Clock"
        Send-Cmd $CMD_UNDO
        $st = Get-WidgetState "clock"
        $back = $st.OnStrip -eq 1 -and (Get-ChromeRect "clock").Selected -eq 1 -and $st.Stored -eq $clock0.Stored -and
                (Get-LastTag) -eq "Clock · widget"
        $results += Report ($gone -and $back) ("V4: clock Delete {0} (widgets '{1}', add '{2}'); Undo back and selected {3}" -f `
            $gone, $ll.Widgets, $ll.Add, $back)

        # V5
        Click-Center (Get-ChromeRect "brand")
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DELETE
        Sync-Editor -Hwnd $ctx.Hwnd
        $addR = Get-AddRect "Brand"
        if ($null -eq $addR) { throw "V5 INFRA -- no Add Brand button" }
        Click-Center $addR
        $st = Get-WidgetState "brand"; $ll = Get-LeftLists
        $ok = $st.OnStrip -eq 1 -and (Get-ChromeRect "brand").Selected -eq 1 -and
              $st.Text -ne $brand0.Text -and $st.Logo -ne $brand0.Logo -and $ll.Add -eq "Zone,Container"
        $results += Report $ok ("V5: Add Brand: on strip {0}, selected {1}, text '{2}', logo '{3}', add '{4}'" -f `
            $st.OnStrip, (Get-ChromeRect "brand").Selected, $st.Text, $st.Logo, $ll.Add)
        Capture-Window -Hwnd $ctx.Hwnd -OutPath (Join-Path $PSScriptRoot "_runs\$scenarioName.readded.png")

        # V6
        $results += Report (Test-Path $logoFile) ("V6: the logo file is still there: {0}" -f (Test-Path $logoFile))

        # V7 — two Undos bring the old settings back; the layout matches its file: Saved.
        Send-Cmd $CMD_UNDO
        Send-Cmd $CMD_UNDO
        $st7 = Get-WidgetState "brand"
        $savedLine = Select-String -Path $tracePath -Encoding UTF8 -Pattern 'bar-rect label="(Saved|Not saved[^"]*)"' |
                     Select-Object -Last 1
        $savedWord = $(if ($savedLine) { $savedLine.Matches[0].Groups[1].Value } else { "" })
        $results += Report ($savedWord -eq "Saved" -and $st7.OnStrip -eq 1 -and (Same-Settings $st7 $brand0)) `
            ("V7: two Undos: text '{0}', logo '{1}'; the top bar says '{2}'" -f $st7.Text, $st7.Logo, $savedWord)
    } finally { Stop-Editor -Ctx $ctx }
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item $logoFile -Force -ErrorAction SilentlyContinue
    if (-not $imagesDirExisted -and (Test-Path $imagesDir) -and
        @(Get-ChildItem $imagesDir -Force).Count -eq 0) {
        Remove-Item $imagesDir -Force -ErrorAction SilentlyContinue
    }
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
