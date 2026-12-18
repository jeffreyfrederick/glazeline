# ──────────────────────────────────────────────────────────────────────
# content_rename_dblclk -- rename a zone, then double-click it into Content mode.
#
# Regression gate for a crash: editing the content of a zone renamed in the same session
# once poisoned a draw and crashed at the next EndDraw. The rename keeps the zone's content
# binding (Profile 3's "main" has role customer_view, which content.gzl binds by role), so
# the double-click must reach a real edit session, not a silent no-op.
#
# PROFILE: Profile 3 with Developer view (the ID field shows only there). Real default
# view: -AutoFit -NoOverlay.
#
#   V1 = clicking "main" selects it (the inspector traces its ZoneId field)
#   V2 = rename main -> main_test via the inspector ZoneId field commits
#   V3 = the inspector traces the ZoneId field for zone "main_test"
#   V4 = double-click on the renamed zone enters Content mode on "main_test", with its
#        columns drawn
#   V5 = the process is still alive 3 s later, and Design closes Content mode at once
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "content_rename_dblclk"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$NEW_ID       = "main_test"
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath -WindowW 1600 -WindowH 1000 -AutoFit -NoOverlay -DeveloperView
try {
    # V1
    $zoneRect = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "main"
    $renameRect = Get-FieldRect -TracePath $tracePath -FieldId "ZoneId" -Zone "main"
    $results += Report ($null -ne $renameRect) "V1: click selects 'main'"
    if ($null -eq $renameRect) { throw "V1 INFRA -- no ZoneId field for 'main'" }

    # V2
    Click-Field -Hwnd $ctx.Hwnd -Rect $renameRect
    Sync-Editor -Hwnd $ctx.Hwnd
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_END
    for ($j = 0; $j -lt 16; ++$j) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
    Type-Text -Hwnd $ctx.Hwnd -Text $NEW_ID
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath ("commit field=ZoneId buffer=`"" + $NEW_ID + "`".*committed=1 mutated=1") "V2"

    # V3
    $postRect = Get-FieldRect -TracePath $tracePath -FieldId "ZoneId" -Zone $NEW_ID
    $results += Report ($null -ne $postRect) ("V3: inspector shows zone '{0}'" -f $NEW_ID)
    if ($null -eq $postRect) { throw "V3 INFRA -- rename did not take; the double-click gate is undefined" }

    # V4
    $hosted = Count-TraceLines $tracePath '\[content\] hosted'
    DblClick-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone $NEW_ID
    $m = Get-EditorMode -TracePath $tracePath
    $entered = ($null -ne $m) -and $m.Mode -eq "Content" -and $m.Zone -eq $NEW_ID
    $results += Report ($entered -and (Count-TraceLines $tracePath '\[content\] hosted') -gt $hosted) `
        ("V4: double-click enters Content on '{0}'" -f $(if ($m) { $m.Zone } else { "" }))

    # V5
    Start-Sleep -Milliseconds 3000   # time: alive 3 s after entering is what V5 checks
    $alive = -not $ctx.Process.HasExited
    $closed = $false
    if ($alive) {
        $designs = Count-TraceLines $tracePath '\[editor\] mode=Design'
        Click-EditorMode -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Design"
        $closed = (Count-TraceLines $tracePath '\[editor\] mode=Design') -eq $designs + 1
    }
    $results += Report ($alive -and $closed) "V5: alive 3 s after entering; Design closes Content mode"
}
finally {
    Stop-Editor -Ctx $ctx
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
