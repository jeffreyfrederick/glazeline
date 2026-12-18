# ──────────────────────────────────────────────────────────────────────
# _structure_helpers.ps1 -- shared by the editor structure tests (structure_*.ps1): boot a
# shipped layout on a fresh copy of assets, click the left list and its Add buttons, post
# menu commands, save, and read the saved layout file back as a flat list.
# Dot-source after _helpers.ps1. The caller sets $script:tracePath and $script:ctx.
# ──────────────────────────────────────────────────────────────────────

$WM_COMMAND      = 0x0111
$CMD_SAVE        = 9
$CMD_UNDO        = 12
$CMD_REDO        = 13
$CMD_CLEAR_STRIP = 23
$CMD_DELETE      = 32
$SHIPPED         = @("Dashboard", "Ticker with Alerts", "Ticker")

function Report($ok, [string]$text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) { "PASS" } else { "FAIL" })), $text)
    return [bool]$ok
}

function Post-Command([int]$cmd) {
    [SmokeP]::PostMessageW($script:ctx.Hwnd, $WM_COMMAND, [IntPtr]$cmd, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $script:ctx.Hwnd
}

function Last-Line([string]$pattern) {
    $m = @(Get-Content $script:tracePath -Encoding UTF8 | Where-Object { $_ -match $pattern })
    if ($m.Count -eq 0) { return $null }
    return $m[-1]
}

# The newest left-list row (or Add button) named $name: @{X; Y; W; H}, waiting up to 3 s.
function Find-LeftRect([string]$kind, [string]$name) {
    $esc = [regex]::Escape($name)
    $pat = $(if ($kind -eq "row") { "left-row group=\w+ name=`"$esc`" selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)" }
             else { "left-add label=`"$esc`" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)" })
    for ($t = 0; $t -lt 60; ++$t) {
        $l = Last-Line $pat
        if ($l -and $l -match $pat) {
            return @{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
        }
        Start-Sleep -Milliseconds 50   # poll interval (3 s in all)
    }
    throw "INFRA -- no left $kind '$name'"
}
function Click-Row([string]$name) {
    $r = Find-LeftRect "row" $name
    Click-At -Hwnd $script:ctx.Hwnd -X ($r.X + 20) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
function Click-StripRow {
    $l = Last-Line 'left-row group=strip name="([^"]*)"'
    if (-not $l -or $l -notmatch 'name="([^"]*)"') { throw "INFRA -- no Strip row" }
    Click-Row $Matches[1]
}
function Click-Add([string]$label) {
    $r = Find-LeftRect "add" $label
    Click-At -Hwnd $script:ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
# The id the last Add zone gave its zone (the add-zone trace line).
function Last-AddedZone {
    $l = Last-Line "add-zone id='([^']*)'"
    if ($l -and $l -match "add-zone id='([^']*)'") { return $Matches[1] }
    return $null
}

function Profile-Path([string]$data, [string]$name) {
    foreach ($f in Get-ChildItem (Join-Path $data "profiles") -Filter *.json) {
        $j = Get-Content $f.FullName -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($j.name -eq $name) { return $f.FullName }
    }
    throw "INFRA -- no profile '$name' in $data"
}
function Read-Profile([string]$path) { return (Get-Content $path -Raw -Encoding UTF8 | ConvertFrom-Json) }

# Save, and wait for the file to change (up to 3 s). Returns the parsed file.
function Save-And-Read([string]$path) {
    $before = (Get-Item $path).LastWriteTimeUtc
    Post-Command $CMD_SAVE
    for ($t = 0; $t -lt 60 -and (Get-Item $path).LastWriteTimeUtc -eq $before; ++$t) { Start-Sleep -Milliseconds 50 }   # poll interval
    return Read-Profile $path
}

# The strip's items as one flat list, depth first: "zone:<id>", "widget:<w>", and a
# container as "[across" ... "]" (or "[stacked").
function Flat-Items($items) {
    $out = @()
    foreach ($it in @($items)) {
        if ($null -eq $it) { continue }
        if ($it.PSObject.Properties.Name -contains "zone")   { $out += "zone:$($it.zone)"; continue }
        if ($it.PSObject.Properties.Name -contains "widget") { $out += "widget:$($it.widget)"; continue }
        $dir = $(if ($it.direction) { $it.direction } else { "across" })
        $out += "[$dir"
        $out += Flat-Items $it.items
        $out += "]"
    }
    return $out
}
function Strip-Flat($j) { return (Flat-Items $j.strip.items) -join " " }
function Count-Containers($j) { return @((Flat-Items $j.strip.items) | Where-Object { $_.StartsWith("[") }).Count }

# Every name the file still uses for a zone: strip items, the zones list, effects.regions,
# effects.transitions and animation_overrides keys.
function File-Mentions($j, [string]$name) {
    $hits = @()
    if ((Flat-Items $j.strip.items) -contains "zone:$name") { $hits += "strip" }
    foreach ($z in @($j.zones)) { if ($z -and ($z.id -eq $name)) { $hits += "zones" } }
    if ($j.effects -and $j.effects.regions -and ($j.effects.regions.PSObject.Properties.Name -contains $name)) { $hits += "effects.regions" }
    if ($j.animation_overrides -and ($j.animation_overrides.PSObject.Properties.Name -contains $name)) { $hits += "animation_overrides" }
    return $hits
}

function Boot-Shipped([string]$name, [string]$data) {
    Set-Content (Join-Path $data "settings.json") "{`"profile`":`"$name`"}" -NoNewline
    $c = Boot-Editor -ProfileName $name -TracePath $script:tracePath -DataDir $data -AutoFit -NoOverlay -WindowW 1600 -WindowH 900
    return $c
}
