# ──────────────────────────────────────────────────────────────────────
# structure_compact_add.ps1 -- an empty container too short for its Add pills shows one small
# "+" that opens the same choices; and the three ways to Add (the canvas, the left list, the
# empty strip's card) put the new item in the same place. One layout (Ticker, a 48 px strip),
# on a fresh copy of assets.
#
#   C1 Add container on the strip: the new empty container is too short for its pills; it
#      shows "Empty container" and one "+" (buttons=1), no Zone / Container pills
#   C2 "+" opens a popup with the two choices
#   P1 "+" then Zone and the left list's Zone (the container selected) save the same strip,
#      the new zone inside the empty container
#   P2 "+" then Container and the left list's Container save the same strip
#   P3 after Clear strip: the card's Zone and the left list's Zone (the strip selected) save
#      the same strip; the card's Brand and the left list's Brand too
# Each Add is undone (one Undo) before the next.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")

$scenarioName = "structure_compact_add"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_POPUP_TRACE = "1"   # the popup says when it opens
$VK_DOWN = 0x28; $VK_RETURN = 0x0D; $VK_ESCAPE = 0x1B

# The newest canvas hint button labeled $label: @{X; Y; W; H; Idx}.
function Hint-Button([string]$label) {
    $pat = "empty-hint-button label=`"$([regex]::Escape($label))`" idx=(\d+) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)"
    $l = Last-Line $pat
    if (-not $l -or $l -notmatch $pat) { return $null }
    return @{ Idx = [int]$Matches[1]; X = [int]$Matches[2]; Y = [int]$Matches[3]; W = [int]$Matches[4]; H = [int]$Matches[5] }
}
function Click-Hint($b) {
    Click-At -Hwnd $script:ctx.Hwnd -X ($b.X + [int]($b.W / 2)) -Y ($b.Y + [int]($b.H / 2))
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
# "+" then the popup's $n-th item (1 = Zone, 2 = Container), by keys.
function Plus-Choose([int]$n) {
    $b = Hint-Button "+"
    if ($null -eq $b) { throw "INFRA -- no '+' on the canvas" }
    $mark = Get-TraceMark $script:tracePath
    Click-Hint $b
    $null = Wait-Trace -TracePath $script:tracePath -Pattern 'popup: ShowPopup opened, 2 items' -Since $mark
    for ($k = 0; $k -lt $n; ++$k) { Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_DOWN }
    Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $script:ctx.Hwnd
}
# Escape ends the Name field edit a new zone starts with, so the next click is plain.
function End-Edit { Press-Key -Hwnd $script:ctx.Hwnd -Vk $VK_ESCAPE; Sync-Editor -Hwnd $script:ctx.Hwnd }
function Undo-Check([string]$label, [string]$expect) {
    Post-Command $CMD_UNDO
    $j = Save-And-Read $script:path
    $script:results += Report ((Strip-Flat $j) -eq $expect) "$label Undo: '$(Strip-Flat $j)'"
}

try {
    $data = New-AssetsCopy -Name $scenarioName
    $script:path = Profile-Path $data "Ticker"
    $script:ctx = Boot-Shipped "Ticker" $data
    try {
        if ((Read-Profile $script:path).strip.height -gt 48) { throw "INFRA -- Ticker's strip is taller than 48 px" }

        # C1
        Click-StripRow
        Click-Add "Container"
        $base = Strip-Flat (Save-And-Read $script:path)
        $hint = Last-Line 'empty-hint kind=container idx=\d+ .* buttons=(\d+)'
        $plus = Hint-Button "+"
        $pills = (Hint-Button "Zone")
        $results += Report ($hint -match 'buttons=1$' -and $null -ne $plus -and $null -eq $pills) `
            "C1 empty container in a 48 px strip: '$hint', '+' $(if ($plus) { "$($plus.W)x$($plus.H)" } else { 'missing' })"
        $containerRow = $(if ($base -match '\[stacked') { "Container · Stacked" } else { "Container · Across" })

        # C2 + P1
        Plus-Choose 1
        $popup = Last-Line 'popup: ShowPopup opened, (\d+) items'
        $results += Report ($popup -match 'opened, 2 items') "C2 '+' opens the choices: '$popup'"
        End-Edit
        $canvas = Strip-Flat (Save-And-Read $script:path)
        Undo-Check "P1 canvas" $base
        Click-Row $containerRow
        Click-Add "Zone"
        End-Edit
        $list = Strip-Flat (Save-And-Read $script:path)
        $results += Report ($canvas -eq $list -and $canvas -match '\[\w+ zone:zone 1 \]') "P1 Zone: canvas '$canvas', left list '$list'"
        Undo-Check "P1 left list" $base

        # P2
        Plus-Choose 2
        $canvas = Strip-Flat (Save-And-Read $script:path)
        Undo-Check "P2 canvas" $base
        Click-Row $containerRow
        Click-Add "Container"
        $list = Strip-Flat (Save-And-Read $script:path)
        $results += Report ($canvas -eq $list -and $canvas -match '\[\w+ \[\w+ \] \]') "P2 Container: canvas '$canvas', left list '$list'"
        Undo-Check "P2 left list" $base

        # P3: the empty strip's card.
        Post-Command $CMD_CLEAR_STRIP
        $empty = Strip-Flat (Save-And-Read $script:path)
        foreach ($what in @("Zone", "Brand")) {
            $b = Hint-Button $what
            if ($null -eq $b -or $b.Idx -ne 0) { throw "INFRA -- no card button '$what'" }
            Click-Hint $b
            End-Edit
            $card = Strip-Flat (Save-And-Read $script:path)
            Undo-Check "P3 card $what" $empty
            Click-StripRow
            Click-Add $what
            End-Edit
            $list = Strip-Flat (Save-And-Read $script:path)
            $results += Report ($card -eq $list -and $card -ne $empty) "P3 $what on the empty strip: card '$card', left list '$list'"
            Undo-Check "P3 left list $what" $empty
        }
    }
    finally { Stop-Editor -Ctx $script:ctx }
}
finally {
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_POPUP_TRACE -ErrorAction SilentlyContinue
    if ($null -ne $savedDataDir) { $env:GLAZELINE_DATA_DIR = $savedDataDir } else { Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue }
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) checks failed)"
exit 1
