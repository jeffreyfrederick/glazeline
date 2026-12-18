# ──────────────────────────────────────────────────────────────────────
# Apply to all layouts, for the brand's and the clock's text color.
#
# Runs on a temporary copy of assets (New-AssetsCopy) with two layouts added, "Ticker B" and
# "Ticker C" (copies of the shipped Ticker), and the shipped Ticker given a gold brand color
# (#FFD700) and a green clock color (#00FF00). Ticker is active. Reads the apply-all,
# undo-many, bar-rect (Saved / Not saved), status-note and left-row test traces; compares the
# layout files byte for byte.
#   Run 1:
#   V1 — The brand's Text card button reads "Apply to all layouts (2)"; the clock's reads
#        "Apply to all layouts (3)" (Ticker with Alerts has a clock but no brand).
#   V2 — The confirmation names the count and the layouts: "Change brand text color in 2
#        layouts:", Ticker B and Ticker C. Cancel changes nothing (still Saved).
#   V3 — Change: 2 layouts changed, Not saved (2 layouts); no file written yet.
#   V4 — The brand button is then dimmed and says "All layouts already use this color"; the
#        clock button still offers 3 (it changes only its own key).
#   V5 — One Undo puts both layouts back (Saved); Save all then leaves every file byte for
#        byte as it was.
#   V6 — Applying again and saving writes the gold brand color into Ticker B and Ticker C, and
#        no clock color.
#   Run 2 (fresh copy): Ticker C's file is changed on disk after the editor read it.
#   V7 — The confirmation counts 1 (Ticker B) and says "Ticker C changed on disk and will be
#        left out."; after Change the status line says so too.
#   V8 — Save all leaves Ticker C's file as the outside change left it.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "apply_text_color_all"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$CMD_UNDO     = 12   # the editor's Undo command id
$CMD_SAVE_ALL = 40   # File > Save all
$WM_COMMAND   = 0x0111
$VK_RETURN    = 0x0D
$GOLD  = "#FFD700"
$GREEN = "#00FF00"
$savedDataDir = $env:GLAZELINE_DATA_DIR

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Last-Match([string]$pattern) {
    $t = Select-String -Path $tracePath -Encoding UTF8 -Pattern $pattern | Select-Object -Last 1
    if (-not $t) { return $null }
    return $t.Matches[0].Groups
}
# A data copy: the shipped layouts, Ticker B and C, Ticker's brand gold and clock green.
function New-Data([string]$name) {
    $d = New-AssetsCopy -Name $name
    $prof = Join-Path $d "profiles"
    $ticker = Get-Content (Join-Path $prof "ticker.json") -Raw -Encoding UTF8
    foreach ($x in @("B", "C")) {
        $copy = $ticker -replace '"name":\s*"Ticker"', ('"name": "Ticker ' + $x + '"')
        Set-Content (Join-Path $prof ("ticker-" + $x.ToLower() + ".json")) $copy -NoNewline -Encoding UTF8
    }
    $gold = $ticker -replace '\{ "widget": "brand",', ('{ "widget": "brand", "color": "' + $GOLD + '",')
    $gold = $gold -replace '\{ "widget": "clock",', ('{ "widget": "clock", "color": "' + $GREEN + '",')
    if ($gold -eq $ticker) { throw "INFRA: could not set Ticker's colors" }
    Set-Content (Join-Path $prof "ticker.json") $gold -NoNewline -Encoding UTF8
    Set-Content (Join-Path $d "settings.json") '{"profile":"Ticker"}' -NoNewline
    return $d
}
function Read-Files([string]$d) {
    $h = @{}
    foreach ($f in Get-ChildItem (Join-Path $d "profiles") -Filter *.json) {
        $h[$f.Name] = [System.IO.File]::ReadAllBytes($f.FullName)
    }
    return $h
}
function Same-Files($a, $b) {
    if ($a.Count -ne $b.Count) { return $false }
    foreach ($k in $a.Keys) {
        if (-not $b.ContainsKey($k)) { return $false }
        if (-not [System.Linq.Enumerable]::SequenceEqual([byte[]]$a[$k], [byte[]]$b[$k])) { return $false }
    }
    return $true
}
function Select-Row([string]$name) {
    $g = Last-Match ('left-row group=\w+ name="' + $name + '" selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)')
    if (-not $g) { throw "no left row $name" }
    Click-At -Hwnd $ctx.Hwnd -X ([int]$g[1].Value + 40) -Y ([int]$g[2].Value + [int]([int]$g[4].Value / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Get-Button([string]$which) {
    $g = Last-Match ('apply-all button which=' + $which + ' enabled=(\d) label="([^"]*)" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)')
    if (-not $g) { return $null }
    return @{ Enabled = [int]$g[1].Value; Label = $g[2].Value; X = [int]$g[3].Value; Y = [int]$g[4].Value
              W = [int]$g[5].Value; H = [int]$g[6].Value }
}
function Click-Button([string]$which) {
    $b = Get-Button $which
    if (-not $b) { throw "no $which Apply to all layouts button" }
    Click-At -Hwnd $ctx.Hwnd -X ($b.X + [int]($b.W / 2)) -Y ($b.Y + [int]($b.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Saved-Label {
    $g = Last-Match 'bar-rect label="((Saved|Not saved)[^"]*)"'
    if (-not $g) { return "" }
    return $g[1].Value
}
function Command([int]$id) {
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$id, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Names-Are([string]$text, [string[]]$want) {
    $got = @(($text -replace ' and ', ', ') -split ', ' | Where-Object { $_ } | Sort-Object)
    return (($got -join "|") -eq (($want | Sort-Object) -join "|"))
}

try {
    # ── Run 1 ──
    $data = New-Data "${scenarioName}_1"
    $orig = Read-Files $data
    $ctx = Boot-Editor -ProfileName "Ticker" -TracePath $tracePath -NoOverlay -WindowH 1000 -DataDir $data
    try {
        Select-Row "Brand"
        $bb = Get-Button "brand"
        Select-Row "Clock"
        $cb = Get-Button "clock"
        $results += Report (($bb -and $bb.Enabled -eq 1 -and $bb.Label -eq "Apply to all layouts (2)") -and
                            ($cb -and $cb.Enabled -eq 1 -and $cb.Label -eq "Apply to all layouts (3)")) `
            ("V1: brand button `"{0}`", clock button `"{1}`"" -f $bb.Label, $cb.Label)

        Select-Row "Brand"
        Click-Button "brand"
        $c = Last-Match 'apply-all confirm which=brand count=(\d+) names="([^"]*)" lead="([^"]*)"'
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
        Sync-Editor -Hwnd $ctx.Hwnd
        $cancelled = [bool](Last-Match 'apply-all cancel which=brand')
        $ok = $c -and ($c[1].Value -eq "2") -and (Names-Are $c[2].Value @("Ticker B", "Ticker C")) -and
              ($c[3].Value -eq "Change brand text color in 2 layouts:") -and $cancelled -and ((Saved-Label) -eq "Saved")
        $results += Report $ok ("V2: confirm count {0}, names `"{1}`", lead `"{2}`"; Cancel -> {3}" -f $c[1].Value, $c[2].Value, $c[3].Value, (Saved-Label))

        Click-Button "brand"
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
        Sync-Editor -Hwnd $ctx.Hwnd
        $d = Last-Match 'apply-all done which=brand changed=(\d+)'
        $same = Same-Files $orig (Read-Files $data)
        $results += Report (($d -and $d[1].Value -eq "2") -and ((Saved-Label) -eq "Not saved (2 layouts)") -and $same) `
            ("V3: changed {0}; {1}; files unchanged before Save: {2}" -f $d[1].Value, (Saved-Label), $same)

        $bb = Get-Button "brand"
        Select-Row "Clock"
        $cb = Get-Button "clock"
        $results += Report (($bb.Enabled -eq 0 -and $bb.Label -eq "All layouts already use this color") -and
                            ($cb.Label -eq "Apply to all layouts (3)")) `
            ("V4: brand button enabled={0} `"{1}`"; clock button `"{2}`"" -f $bb.Enabled, $bb.Label, $cb.Label)

        Command $CMD_UNDO
        $u = Last-Match 'undo-many undo layouts=(\d+) kept="([^"]*)"'
        $label = Saved-Label
        Command $CMD_SAVE_ALL
        $same = Same-Files $orig (Read-Files $data)
        $results += Report (($u -and $u[1].Value -eq "2" -and $u[2].Value -eq "") -and $label -eq "Saved" -and $same) `
            ("V5: one Undo restored {0} layouts, then {1}; after Save all every file is byte for byte the same: {2}" -f $u[1].Value, $label, $same)

        Select-Row "Brand"
        Click-Button "brand"
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
        Sync-Editor -Hwnd $ctx.Hwnd
        Command $CMD_SAVE_ALL
        $okFiles = $true
        foreach ($f in @("ticker-b.json", "ticker-c.json")) {
            $t = Get-Content (Join-Path $data "profiles\$f") -Raw -Encoding UTF8
            if ($t -notmatch [regex]::Escape($GOLD) -or $t -match [regex]::Escape($GREEN)) { $okFiles = $false }
        }
        $twa = Same-Files @{ a = $orig["ticker-with-alerts.json"] } @{ a = [System.IO.File]::ReadAllBytes((Join-Path $data "profiles\ticker-with-alerts.json")) }
        $results += Report ($okFiles -and $twa -and ((Saved-Label) -eq "Saved")) `
            ("V6: after Save all Ticker B and C hold the brand color and no clock color: {0}; Ticker with Alerts untouched: {1}" -f $okFiles, $twa)
    }
    catch { $results += Report $false "Run 1 stopped: $_" }
    finally { Stop-Editor -Ctx $ctx }
    Remove-Item $data -Recurse -Force -ErrorAction SilentlyContinue

    # ── Run 2: Ticker C changed on disk ──
    $data = New-Data "${scenarioName}_2"
    $ctx = Boot-Editor -ProfileName "Ticker" -TracePath $tracePath -NoOverlay -WindowH 1000 -DataDir $data
    try {
        $cPath = Join-Path $data "profiles\ticker-c.json"
        Add-Content $cPath "`n" -NoNewline
        $cBytes = [System.IO.File]::ReadAllBytes($cPath)
        Select-Row "Brand"
        Click-Button "brand"
        $c = Last-Match 'apply-all confirm which=brand count=(\d+) names="([^"]*)" lead="[^"]*" disk="([^"]*)"'
        Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
        Sync-Editor -Hwnd $ctx.Hwnd
        $note = Last-Match 'status-note text="([^"]*)"'
        $ok = $c -and $c[1].Value -eq "1" -and $c[2].Value -eq "Ticker B" -and
              $c[3].Value -eq "Ticker C changed on disk and will be left out." -and
              $note -and $note[1].Value -like "*Ticker C changed on disk and was left out.*"
        $results += Report $ok ("V7: confirm count {0} names `"{1}`" disk `"{2}`"; status `"{3}`"" -f $c[1].Value, $c[2].Value, $c[3].Value, $note[1].Value)
        Command $CMD_SAVE_ALL
        $kept = [System.Linq.Enumerable]::SequenceEqual([byte[]]$cBytes, [byte[]][System.IO.File]::ReadAllBytes($cPath))
        $bText = Get-Content (Join-Path $data "profiles\ticker-b.json") -Raw -Encoding UTF8
        $results += Report ($kept -and $bText -match [regex]::Escape($GOLD)) ("V8: Ticker C's file kept the outside change: {0}; Ticker B saved with the color: {1}" -f $kept, ($bText -match [regex]::Escape($GOLD)))
    }
    catch { $results += Report $false "Run 2 stopped: $_" }
    finally { Stop-Editor -Ctx $ctx }
    Remove-Item $data -Recurse -Force -ErrorAction SilentlyContinue
}
finally {
    $env:GLAZELINE_DATA_DIR = $savedDataDir
}

$passes = ($results | Where-Object { $_ }).Count
if ($results.Count -gt 0 -and $passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
