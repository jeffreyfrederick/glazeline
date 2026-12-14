# Content editor, end to end: select, type, undo, redo, add, delete, slides,
# save and cancel. the test content.scl is restored afterwards.

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "dock_content_editor"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$contentPath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\content.scl"))
$original     = [System.IO.File]::ReadAllBytes($contentPath)

# Latest centre point of a named control, in dock coordinates.
function Get-Control([string]$Name) {
    $line = Get-Content $tracePath -Encoding UTF8 | Where-Object { $_ -match '^\[content\] layout' } | Select-Object -Last 1
    if ($line -match " $([regex]::Escape($Name))=(-?\d+),(-?\d+)") { return @{ X = [int]$Matches[1]; Y = [int]$Matches[2] } }
    throw "control '$Name' is not on screen: $line"
}
function Click-Control([string]$Name) { $c = Get-Control $Name; Click-At -Hwnd $script:dock -X $c.X -Y $c.Y; Start-Sleep -Milliseconds 250 }
function Get-LastEdit { Get-Content $tracePath -Encoding UTF8 | Where-Object { $_ -match '^\[content\] (?!layout)' } | Select-Object -Last 1 }
function Check([string]$Name, [bool]$Ok) {
    Write-Host ("  {0} {1}" -f $(if ($Ok) { "PASS" } else { "FAIL" }), $Name)
    if (-not $Ok) { Write-Host "       last edit: $(Get-LastEdit)" }
    $script:results += $Ok
}
function Open-Dock {
    DblClick-At -Hwnd $ctx.Hwnd -X $coord.X -Y $coord.Y
    $script:dock = Wait-DockOpen -TimeoutMs 3000
    if ($script:dock -eq [IntPtr]::Zero) { throw "dock did not open" }
    Start-Sleep -Milliseconds 600
}

$results = @()
$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath
try {
    $coord = Discover-CanvasLeaf -MainHwnd $ctx.Hwnd -TracePath $tracePath -ZoneName "main"
    if ($null -eq $coord) { throw "zone 'main' not found" }

    Open-Dock
    Click-Control "add-slide"
    Check "add slide starts with placeholder text selected" ((Get-LastEdit) -match 'add-slide .*dirty=1 undo=1 .*text="New slide"')
    Type-Text -Hwnd $dock -Text "Hello"
    Check "typing replaces the placeholder" ((Get-LastEdit) -match 'undo=6 .*text="Hello"')

    Post-TestCommand-Undo -Hwnd $ctx.Hwnd
    Post-TestCommand-Undo -Hwnd $ctx.Hwnd
    Check "undo steps back" ((Get-LastEdit) -match 'undo sel=0 .*undo=4 redo=2 text="Hel"')
    Post-TestCommand-Redo -Hwnd $ctx.Hwnd
    Post-TestCommand-Redo -Hwnd $ctx.Hwnd
    Check "redo restores the text and stays dirty" ((Get-LastEdit) -match 'redo sel=0 .*dirty=1 undo=6 redo=0 text="Hello"')

    Press-Key -Hwnd $dock -Vk $VK_HOME
    Press-Key -Hwnd $dock -Vk $VK_DELETE
    Check "Home then Delete removes the first letter" ((Get-LastEdit) -match 'caret=0 .*text="ello"')
    Type-Text -Hwnd $dock -Text "J"
    if (-not (Test-Path (Join-Path $PSScriptRoot "_runs"))) { New-Item -ItemType Directory (Join-Path $PSScriptRoot "_runs") | Out-Null }
    Capture-Window -Hwnd $dock -OutPath (Join-Path $PSScriptRoot "_runs\$scenarioName.png")

    Press-Key -Hwnd $dock -Vk $VK_RETURN
    Check "Enter saves and closes" (Wait-DockClosed -TimeoutMs 3000)
    $saved = [System.IO.File]::ReadAllText($contentPath)
    Check "the new slide is in content.scl" ($saved -match '>Jello<')

    $before = [System.IO.File]::ReadAllText($contentPath)
    Open-Dock
    Click-Control "del-slide"
    Check "delete slide" ((Get-LastEdit) -match 'delete-slide .*dirty=1')
    Press-Key -Hwnd $dock -Vk $VK_ESCAPE
    Check "Esc closes" (Wait-DockClosed -TimeoutMs 3000)
    Check "Esc leaves the file alone" ([System.IO.File]::ReadAllText($contentPath) -eq $before)

    # A read-only file must keep the dock open and the edit alive.
    Open-Dock
    Click-Control "add-slide"
    Set-ItemProperty $contentPath IsReadOnly $true
    Press-Key -Hwnd $dock -Vk $VK_RETURN
    Start-Sleep -Milliseconds 800
    $box = [SmokeP]::FindWindowW("#32770", "Glazeline")
    Check "a failed save is reported" ($box -ne [IntPtr]::Zero)
    if ($box -ne [IntPtr]::Zero) { [SmokeP]::PostMessageW($box, 0x0010, [IntPtr]0, [IntPtr]0) | Out-Null; Start-Sleep -Milliseconds 500 }
    Check "the dock stays open with the edit" (([SmokeP]::FindWindowW("GlazelineDock", [NullString]::Value) -ne [IntPtr]::Zero) -and ((Get-LastEdit) -match 'save-failed .*dirty=1'))
    Set-ItemProperty $contentPath IsReadOnly $false
    Press-Key -Hwnd $dock -Vk $VK_ESCAPE
    [void](Wait-DockClosed -TimeoutMs 3000)
    Check "still running" (-not $ctx.Process.HasExited)
}
catch { Write-Host "  ERROR $_"; $results += $false }
finally {
    Stop-Editor -Ctx $ctx
    Set-ItemProperty $contentPath IsReadOnly $false
    [System.IO.File]::WriteAllBytes($contentPath, $original)
    Remove-Item "$contentPath.bak" -ErrorAction SilentlyContinue
}

$failed = @($results | Where-Object { -not $_ }).Count
Write-Output "$scenarioName : $($results.Count - $failed)/$($results.Count) passed"
exit $(if ($failed) { 1 } else { 0 })
