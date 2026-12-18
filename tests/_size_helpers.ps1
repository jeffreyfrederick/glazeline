# ──────────────────────────────────────────────────────────────────────
# _size_helpers.ps1 -- shared by the SIZE card tests (size_*.ps1): read the card's trace,
# click its Fixed / Fill segments and type into its fields, scrolled into view first.
# Dot-source after _helpers.ps1 and _structure_helpers.ps1. The caller sets
# $script:tracePath and $script:ctx.
# ──────────────────────────────────────────────────────────────────────

$VK_RETURN = 0x0D; $VK_END = 0x23; $VK_BACK = 0x08

# Boot a shipped layout like Boot-Shipped, with Developer view on when asked.
function Boot-ShippedSize([string]$name, [string]$data, [switch]$DeveloperView) {
    Set-Content (Join-Path $data "settings.json") "{`"profile`":`"$name`"}" -NoNewline
    return Boot-Editor -ProfileName $name -TracePath $script:tracePath -DataDir $data -AutoFit `
                       -NoOverlay -WindowW 1600 -WindowH 900 -DeveloperView:$DeveloperView
}

# A rect from $get, scrolled into the inspector's view (up to 8 wheel steps).
function Size-Visible([scriptblock]$get) {
    for ($i = 0; $i -lt 8; ++$i) {
        $r = & $get
        if ($null -eq $r) { Sync-Editor -Hwnd $script:ctx.Hwnd; continue }
        if ($r.Y -lt 60) {
            Scroll-Wheel -Hwnd $script:ctx.Hwnd -X ($r.X + 4) -Y 300 -Notches 2
        } elseif ($r.Y + $r.H -gt $script:ctx.MainH - 120) {
            Scroll-Wheel -Hwnd $script:ctx.Hwnd -X ($r.X + 4) -Y 300 -Notches -2
        } else { return $r }
        Sync-Editor -Hwnd $script:ctx.Hwnd
    }
    return (& $get)
}

# Click one Fixed / Fill segment ($field WidthKind or HeightKind) of the item keyed $zone
# ("" for a container or the strip).
function Click-Kind([string]$field, [string]$choice, [string]$zone = "") {
    $r = Size-Visible { Get-SegmentRect -TracePath $script:tracePath -FieldId $field -Choice $choice -Zone $zone }
    if ($null -eq $r) { throw "INFRA -- no segment $field '$choice' zone='$zone'" }
    Click-At -Hwnd $script:ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $script:ctx.Hwnd
}

# Type $text into the field $field of the item keyed $zone, replacing what it holds, and
# press Enter.
function Type-Size([string]$field, [string]$text, [string]$zone = "") {
    $r = Size-Visible { Get-FieldRect -TracePath $script:tracePath -FieldId $field -Zone $zone }
    if ($null -eq $r) { throw "INFRA -- no field $field zone='$zone'" }
    Click-Field -Hwnd $script:ctx.Hwnd -Rect $r
    Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_END
    for ($k = 0; $k -lt 8; ++$k) { Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_BACK }
    Type-Text -Hwnd $script:ctx.Hwnd -Text $text
    Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $script:ctx.Hwnd
}

# The newest SIZE card trace line: @{Which; Key; W; H; NowW; NowH; Share; Free; Own; Note}.
function Last-SizeCard {
    $pat = 'size-card which=(\w+) key="([^"]*)" w=(\w+) h=(\w+) now=(\d+)x(\d+) share=([\d.]+) free=(\d+) own=(\d) note="([^"]*)"'
    $l = Last-Line $pat
    if (-not $l -or $l -notmatch $pat) { return $null }
    return @{ Which = $Matches[1]; Key = $Matches[2]; W = $Matches[3]; H = $Matches[4]
              NowW = [int]$Matches[5]; NowH = [int]$Matches[6]; Share = [double]$Matches[7]
              Free = [int]$Matches[8]; Own = [int]$Matches[9]; Note = $Matches[10] }
}

# The newest size note ("[inspector] size-note ... text=") or $null.
function Last-SizeNote {
    $l = Last-Line 'size-note axis=\w+ value=\d+ text="([^"]*)"'
    if ($l -and $l -match 'text="([^"]*)"') { return $Matches[1] }
    return $null
}

# A strip item of a saved file by zone id or widget name (depth first), or $null.
function Find-Item($items, [string]$name) {
    foreach ($it in @($items)) {
        if ($null -eq $it) { continue }
        $props = $it.PSObject.Properties.Name
        if (($props -contains "zone" -and $it.zone -eq $name) -or
            ($props -contains "widget" -and $it.widget -eq $name)) { return $it }
        if ($props -contains "items") {
            $f = Find-Item $it.items $name
            if ($null -ne $f) { return $f }
        }
    }
    return $null
}

# A size key of an item as the file writes it: the number, "fill", {"fill":n} as "fill:n",
# or "-" when the key is absent.
function Size-Key($item, [string]$key) {
    if ($null -eq $item) { return "?" }
    if ($item.PSObject.Properties.Name -notcontains $key) { return "-" }
    $v = $item.$key
    if ($v -is [string]) { return $v }
    if ($v -is [System.Management.Automation.PSCustomObject]) { return "fill:$($v.fill)" }
    return "$v"
}
