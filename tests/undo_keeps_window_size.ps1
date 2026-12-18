# ──────────────────────────────────────────────────────────────────────
# undo_keeps_window_size.ps1 -- Undo and Redo leave the editor window's size alone, even
# when it is smaller than the editor's minimum, unless the step itself changed the window.
# Works on a fresh copy of assets.
#
# Ticker with Alerts (strip 1280 wide: the editor's minimum width is 1856), window 1600 x 900:
#   K1 Add zone, Undo, Redo: the window stays 1600 x 900 after each
#   K2 typed strip Width 1400 (the window may grow to fit it): Undo puts the window back to
#      1600 x 900, Redo to the size the edit gave it
#   K3 Save: the window keeps its size
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
. (Join-Path $PSScriptRoot "_structure_helpers.ps1")
. (Join-Path $PSScriptRoot "_size_helpers.ps1")

$scenarioName = "undo_keeps_window_size"
$script:tracePath = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_HOVER_TRACE = "1"   # the add-zone line names the new zone
$WIN_W = 1600; $WIN_H = 900        # Boot-ShippedSize's window

# The window's outer size as "W x H".
function Window-Size {
    $r = New-Object SmokeP+RECT
    [SmokeP]::GetWindowRect($script:ctx.Hwnd, [ref]$r) | Out-Null
    return "$($r.Right - $r.Left) x $($r.Bottom - $r.Top)"
}

try {
    $data = New-AssetsCopy -Name $scenarioName
    $path = Profile-Path $data "Ticker with Alerts"
    $script:ctx = Boot-ShippedSize "Ticker with Alerts" $data
    try {
        $want = "$WIN_W x $WIN_H"
        $boot = Window-Size
        if ($boot -ne $want) { throw "INFRA -- the window booted at $boot, not $want" }

        # K1
        Click-StripRow
        Click-Add "Zone"
        $id = Last-AddedZone
        $afterAdd = Window-Size
        Post-Command $CMD_UNDO
        $afterUndo = Window-Size
        Post-Command $CMD_REDO
        $afterRedo = Window-Size
        $results += Report ($null -ne $id -and $afterAdd -eq $want -and $afterUndo -eq $want -and $afterRedo -eq $want) `
            "K1 Add zone '$id': $afterAdd; Undo: $afterUndo; Redo: $afterRedo (want $want)"
        Post-Command $CMD_UNDO

        # K2
        Click-StripRow
        Type-Size "SizeW" "1400"
        $edited = Window-Size
        Post-Command $CMD_UNDO
        $afterUndo = Window-Size
        Post-Command $CMD_REDO
        $afterRedo = Window-Size
        $results += Report ($afterUndo -eq $want -and $afterRedo -eq $edited) `
            "K2 strip Width 1400: $edited; Undo: $afterUndo (want $want); Redo: $afterRedo (want $edited)"

        # K3
        $j = Save-And-Read $path
        $afterSave = Window-Size
        $results += Report ("$($j.strip.width)" -eq "1400" -and $afterSave -eq $edited) `
            "K3 Save: width=$($j.strip.width), window $afterSave (want $edited)"
    }
    finally { Stop-Editor -Ctx $script:ctx }
}
finally {
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    if ($null -ne $savedDataDir) { $env:GLAZELINE_DATA_DIR = $savedDataDir } else { Remove-Item env:GLAZELINE_DATA_DIR -ErrorAction SilentlyContinue }
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) checks failed)"
exit 1
