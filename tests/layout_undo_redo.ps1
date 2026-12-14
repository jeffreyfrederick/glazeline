# Layout undo and redo keep both states intact through repeated cycles and
# across saves, and the editor survives losing its graphics device.

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "layout_undo_redo"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\profiles\nested-sidebar-dashboard.json"))
$original     = [System.IO.File]::ReadAllBytes($profilePath)
$ADD = 30; $UNDO = 12; $REDO = 13; $SAVE = 9

function Send-Command([int]$Cmd) {
    [SmokeP]::PostMessageW($ctx.Hwnd, 0x0111, [IntPtr]$Cmd, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 350
}
function Get-Saved { Send-Command $SAVE; return [System.IO.File]::ReadAllText($profilePath) }
function Check([string]$Name, [bool]$Ok) {
    Write-Host ("  {0} {1}" -f $(if ($Ok) { "PASS" } else { "FAIL" }), $Name)
    $script:results += $Ok
}

$results = @()
$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
try {
    $start = Get-Saved
    Send-Command $ADD
    $added = Get-Saved
    Check "adding a zone changes the file" ($added -ne $start)
    foreach ($round in 1..3) {
        Send-Command $UNDO
        Check "round ${round}: undo returns to the start, also after a save" ((Get-Saved) -eq $start)
        Send-Command $REDO
        Check "round ${round}: redo returns the added zone" ((Get-Saved) -eq $added)
    }

    [SmokeP]::PostMessageW($ctx.Hwnd, 0x8004, [IntPtr]0, [IntPtr]0) | Out-Null   # drop the render target
    Start-Sleep -Milliseconds 800
    Check "still running after a device loss" (-not $ctx.Process.HasExited)
    Send-Command $UNDO
    Check "edits still work after a device loss" ((Get-Saved) -eq $start)
    Capture-Window -Hwnd $ctx.Hwnd -OutPath (Join-Path $PSScriptRoot "_runs\$scenarioName.png")
}
finally {
    Stop-Editor -Ctx $ctx
    [System.IO.File]::WriteAllBytes($profilePath, $original)
}

$failed = @($results | Where-Object { -not $_ }).Count
Write-Output "$scenarioName : $($results.Count - $failed)/$($results.Count) passed"
exit $(if ($failed) { 1 } else { 0 })
