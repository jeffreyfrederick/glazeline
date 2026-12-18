# ──────────────────────────────────────────────────────────────────────
# structure_landing_marker.ps1 -- dragging a zone into another container shows where it
# will land before the button is released (picture 28), and the drop lands there.
# Works on a fresh copy of assets. Drags are posted mouse messages (button held between
# the moves and the release).
#
# Dashboard (a stacked strip: an across container of weather, markets, alerts; headlines):
#   L1 headlines dragged over the right part of weather: before release the landing is the
#      top container (dest=1) at index 1, and the marker is drawn as a bar in the gap
#      between weather and markets; nothing has moved yet (the zone rects are as before)
#   L2 release: headlines sits between weather and markets in the saved file, selected (the
#      strip's only item is now that container, so the file keeps it inside a stacked one:
#      format 2 reads a lone container item as the strip itself)
#   L3 one Undo: the file as it was
#   L4 alerts dragged out onto the strip, below headlines' middle: the landing is the strip
#      (dest=0) at its end, the marker a bar across the strip's bottom; release: alerts is
#      the strip's last item in the file
#   L5 Esc during a drag: nothing changes
# Ticker:
#   L6 the brand dragged into the middle: the status line says the brand and clock can only
#      sit at the strip's ends; release changes nothing
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "structure_landing_marker"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DRAG_TRACE = "1"
$VK_ESCAPE = 0x1B
$WIDGET_NOTE = "For now the brand and the clock can only sit at the start or the end of the strip."

function Zone([string]$id) {
    $l = Get-StripLayout -TracePath $script:tracePath
    foreach ($z in $l.Zones) { if ($z.Zone -eq $id) { return $z } }
    throw "INFRA -- no zone '$id'"
}
function Press([int]$x, [int]$y) {
    $script:px = $x; $script:py = $y
    [SmokeP]::PostMessageW($script:ctx.Hwnd, $script:WM_LBUTTONDOWN, [IntPtr]$script:MK_LBUTTON, (MakeLParam $x $y)) | Out-Null
    Start-Sleep -Milliseconds 80   # input pacing: press, then move
}
function MoveTo([int]$x, [int]$y) {
    for ($i = 1; $i -le 10; ++$i) {
        $nx = [int]($script:px + ($x - $script:px) * $i / 10); $ny = [int]($script:py + ($y - $script:py) * $i / 10)
        [SmokeP]::PostMessageW($script:ctx.Hwnd, $script:WM_MOUSEMOVE, [IntPtr]$script:MK_LBUTTON, (MakeLParam $nx $ny)) | Out-Null
        Start-Sleep -Milliseconds 30   # input pacing: the pointer's speed
    }
    $script:px = $x; $script:py = $y
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
function Release {
    [SmokeP]::PostMessageW($script:ctx.Hwnd, $script:WM_LBUTTONUP, [IntPtr]0, (MakeLParam $script:px $script:py)) | Out-Null
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
function Last-Landing {
    $l = Last-Line 'drop-landing ok=(\d) dest=(-?\d+) box=(\d) x=(-?\d+) y=(-?\d+) w=(-?\d+) h=(-?\d+)'
    if (-not $l -or $l -notmatch 'drop-landing ok=(\d) dest=(-?\d+) box=(\d) x=(-?\d+) y=(-?\d+) w=(-?\d+) h=(-?\d+)') { return $null }
    return @{ Ok = [int]$Matches[1]; Dest = [int]$Matches[2]; Box = [int]$Matches[3]
              X = [int]$Matches[4]; Y = [int]$Matches[5]; W = [int]$Matches[6]; H = [int]$Matches[7] }
}
function Last-Note {
    $l = Last-Line 'status-note text="'
    if ($l -and $l -match 'status-note text="(.*)"$') { return $Matches[1] }
    return ""
}

try {
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Dashboard"
    $script:ctx = Boot-Shipped "Dashboard" $data
    try {
        $j0 = Save-And-Read $path
        $base = Strip-Flat $j0
        $we = Zone "weather"; $ma = Zone "markets"; $he = Zone "headlines"
        Press ($he.X + [int]($he.W / 2)) ($he.Y + [int]($he.H / 2))
        MoveTo ($we.X + [int]($we.W * 0.8)) ($we.Y + [int]($we.H / 2))
        $land = Last-Line 'drag: landing found=1 ok=1 dest=(\d+) parent=\S+ index=(\d+)'
        $mk = Last-Landing
        $still = Zone "headlines"
        $between = $null -ne $mk -and $mk.Ok -eq 1 -and $mk.Box -eq 0 -and $mk.W -le 4 -and
                   $mk.X -ge ($we.X + $we.W - 4) -and $mk.X -le ($ma.X + 4)
        $results += Report ($land -match 'dest=1 parent=\S+ index=1 ' -and $between -and $still.Y -eq $he.Y) `
            "L1 before release: '$land', marker x=$($mk.X) w=$($mk.W) (weather ends $($we.X + $we.W), markets starts $($ma.X)), headlines not moved"
        Release
        $j = Save-And-Read $path
        $sel = Last-Line 'left-row group=zones name="headlines" selected=1'
        $results += Report ((Strip-Flat $j) -eq "[stacked [across zone:weather zone:headlines zone:markets zone:alerts ] ]" -and $sel) "L2 landed: '$(Strip-Flat $j)', selected=$([bool]$sel)"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path
        $results += Report ((Strip-Flat $j) -eq $base) "L3 Undo: '$(Strip-Flat $j)'"

        $al = Zone "alerts"; $he = Zone "headlines"; $root = (Get-StripLayout -TracePath $script:tracePath).Zones | Where-Object { $_.Idx -eq 0 }
        Press ($al.X + [int]($al.W / 2)) ($al.Y + [int]($al.H / 2))
        MoveTo ($he.X + [int]($he.W / 2)) ($he.Y + [int]($he.H * 0.8))
        $land = Last-Line 'drag: landing found=1 ok=1 dest=(\d+) parent=\S+ index=(\d+)'
        $mk = Last-Landing
        $atEnd = $null -ne $mk -and $mk.Dest -eq 0 -and $mk.H -le 4 -and [Math]::Abs($mk.Y + 1 - ($root.Y + $root.H)) -le 4
        $results += Report ($land -match 'dest=0 parent=\S+ index=2 ' -and $atEnd) "L4 before release: '$land', marker y=$($mk.Y) (strip ends $($root.Y + $root.H))"
        Release
        $j = Save-And-Read $path
        $results += Report ((Strip-Flat $j) -eq "[across zone:weather zone:markets ] zone:headlines zone:alerts") "L4 landed: '$(Strip-Flat $j)'"
        Post-Command $CMD_UNDO
        $j = Save-And-Read $path

        $we = Zone "weather"; $he = Zone "headlines"
        Press ($we.X + [int]($we.W / 2)) ($we.Y + [int]($we.H / 2))
        MoveTo ($he.X + [int]($he.W / 2)) ($he.Y + [int]($he.H / 2))
        Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_ESCAPE
        Release
        $j = Save-And-Read $path
        $results += Report ((Strip-Flat $j) -eq $base) "L5 Esc: '$(Strip-Flat $j)'"
    }
    finally { Stop-Editor -Ctx $script:ctx }

    $path = Profile-Path $data "Ticker"
    $script:ctx = Boot-Shipped "Ticker" $data
    try {
        $j0 = Save-And-Read $path
        $l = Get-StripLayout -TracePath $script:tracePath
        $b = $l.Brand; $he = Zone "headlines"
        Press ($b.X + [int]($b.W / 2)) ($b.Y + [int]($b.H / 2))
        MoveTo ($he.X + [int]($he.W / 2)) ($he.Y + [int]($he.H / 2))
        $note = Last-Note
        Release
        $refused = Last-Line 'drag: widget-refused widget=brand'
        $j = Save-And-Read $path
        $results += Report ($note -eq $WIDGET_NOTE -and $refused -and (Strip-Flat $j) -eq (Strip-Flat $j0)) "L6 brand into the middle: note '$note', strip '$(Strip-Flat $j)'"
    }
    finally { Stop-Editor -Ctx $script:ctx }
}
finally {
    Remove-Item env:GLAZELINE_DRAG_TRACE -ErrorAction SilentlyContinue
    if ($null -ne $savedDataDir) { $env:GLAZELINE_DATA_DIR = $savedDataDir } else { Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue }
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) checks failed)"
exit 1
