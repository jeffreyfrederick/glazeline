# ──────────────────────────────────────────────────────────────────────
# content_edit -- double-click a zone, edit its content, save, come back.
#
# A double-click on a zone in Design enters Content mode with that zone. This checks the
# whole round trip: enter, type, save on the way out, enter again with a clean session.
#
# PROFILE: Profile 3 (zones main and alerts; content.gzl has both). Real default view:
# -AutoFit -NoOverlay. The fixture content.gzl is restored at the end.
#
#   V1 = double-click on "main" enters Content mode on main
#   V2 = Content mode's columns are drawn in the main window (the strip is traced)
#   V3 = typing into the first item marks the content changed; the process stays up
#   V4 = Design, then Save (Enter): back in Design and content.gzl has the typed text
#   V5 = a second double-click on "main" enters Content mode on main again
#   V6 = nothing is left over: Design closes at once (no unsaved prompt); process alive
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "content_edit"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$contentPath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\content.gzl"))
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Mode-Text {
    $m = Get-EditorMode -TracePath $tracePath
    if ($null -eq $m) { return "none" }
    return ("{0} zone='{1}'" -f $m.Mode, $m.Zone)
}

$contentBackup = [System.IO.File]::ReadAllBytes($contentPath)
$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath -WindowW 1600 -WindowH 1000 -AutoFit -NoOverlay
try {

    # V1
    DblClick-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "main"
    $m = Get-EditorMode -TracePath $tracePath
    $results += Report (($null -ne $m) -and $m.Mode -eq "Content" -and $m.Zone -eq "main") ("V1: double-click enters {0}" -f (Mode-Text))

    # V2
    $strip = Get-HostedPoint -TracePath $tracePath -Name "strip"
    $results += Report (($null -ne $strip) -and $strip.X -gt 0 -and $strip.Y -gt 0) "V2: columns drawn in the main window"

    # V3
    Type-IntoFirstItem -Hwnd $ctx.Hwnd -TracePath $tracePath -Text "abcXY"
    $dirty = (Count-TraceLines $tracePath '\[content\] \S+ sel=\d+ caret=\d+ dirty=1 .*text="[^"]*abcXY') -gt 0
    $results += Report ($dirty -and -not $ctx.Process.HasExited) "V3: typing marks the content changed"

    # V4
    $designs = Count-TraceLines $tracePath '\[editor\] mode=Design'
    Click-EditorMode -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Design"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $saved = [System.IO.File]::ReadAllText($contentPath)
    $results += Report (((Count-TraceLines $tracePath '\[editor\] mode=Design') -eq $designs + 1) -and
                        $saved.Contains("abcXY")) "V4: Save writes content.gzl and returns to Design"
    Sync-Editor -Hwnd $ctx.Hwnd

    # V5
    DblClick-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "main"
    $m = Get-EditorMode -TracePath $tracePath
    $results += Report (($null -ne $m) -and $m.Mode -eq "Content" -and $m.Zone -eq "main") ("V5: second double-click enters {0}" -f (Mode-Text))

    # V6
    $designs = Count-TraceLines $tracePath '\[editor\] mode=Design'
    Click-EditorMode -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Design"
    $results += Report (((Count-TraceLines $tracePath '\[editor\] mode=Design') -eq $designs + 1) -and
                        -not $ctx.Process.HasExited) "V6: Design closes at once; process alive"
}
finally {
    Stop-Editor -Ctx $ctx
    [System.IO.File]::WriteAllBytes($contentPath, $contentBackup)
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
