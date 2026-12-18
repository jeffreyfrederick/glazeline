# ──────────────────────────────────────────────────────────────────────
# content_state_isolation -- undo / redo in Content mode, and no state carried from one
# zone's session to the next.
#
# CLUSTER A -- undo / redo:
#   Double-click "main", type "abc", then undo and redo through the WM_APP test hooks
#   (Ctrl+Z / Ctrl+Y without SendInput). Each step is traced; the process stays up. Leave
#   with Don't save.
#
# CLUSTER B -- main then alerts, no residue:
#   Double-click "main", type "MMM", leave with Don't save. Double-click "alerts": Content
#   mode is on alerts, not main; typing there shows alerts' own text, without "MMM".
#
# PROFILE: Profile 3. Real default view: -AutoFit -NoOverlay. The fixture content.gzl is
# restored at the end.
#
#   V1 = double-click enters Content on main
#   V2 = typing "abc" marks the content changed
#   V3 = undo is traced and the item's text no longer has "abc"; process alive
#   V4 = redo is traced and the text has "abc" again; process alive
#   V5 = Don't save: back in Design
#   V6 = main session: enter, type "MMM", Don't save
#   V7 = double-click on alerts enters Content on alerts (not main)
#   V8 = alerts' edit carries no "MMM"; process alive at the end
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "content_state_isolation"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$contentPath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\content.gzl"))
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function In-Content([string]$zone) {
    $m = Get-EditorMode -TracePath $tracePath
    return ($null -ne $m) -and $m.Mode -eq "Content" -and $m.Zone -eq $zone
}
# Text of the selected item on the newest "[content] <what> ..." edit line for `what`.
function Last-EditText([string]$what) {
    $t = Select-String -Path $tracePath -Pattern ('\[content\] ' + $what + ' sel=\d+ caret=\d+ dirty=\d .*text="([^"]*)"') |
         Select-Object -Last 1
    if (-not $t) { return $null }
    return $t.Matches[0].Groups[1].Value
}
function Leave-DontSave {
    $designs = Count-TraceLines $tracePath '\[editor\] mode=Design'
    Click-EditorMode -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Design"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_TAB
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd   # also lets the zone rects settle back on the canvas
    $ok = (Count-TraceLines $tracePath '\[editor\] mode=Design') -eq $designs + 1
    return $ok
}

$contentBackup = [System.IO.File]::ReadAllBytes($contentPath)
$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath -WindowW 1600 -WindowH 1000 -AutoFit -NoOverlay
try {
    # ════════════════════════════════════════════════════════════════
    # CLUSTER A -- undo / redo
    # ════════════════════════════════════════════════════════════════
    DblClick-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "main"
    $v1 = In-Content "main"
    $results += Report $v1 "V1: double-click enters Content on main"
    if (-not $v1) { throw "CLUSTER A INFRA -- Content mode did not open on main" }

    Type-IntoFirstItem -Hwnd $ctx.Hwnd -TracePath $tracePath -Text "abc"
    $typed = Count-TraceLines $tracePath '\[content\] \S+ sel=\d+ caret=\d+ dirty=1 .*text="[^"]*abc'
    $results += Report ($typed -gt 0) "V2: typing marks the content changed"

    $undos = Count-TraceLines $tracePath '\[content\] undo '
    Post-TestCommand-Undo -Hwnd $ctx.Hwnd
    $u = Last-EditText "undo"
    $results += Report (((Count-TraceLines $tracePath '\[content\] undo ') -eq $undos + 1) -and ($null -ne $u) -and
                        -not $u.Contains("abc") -and -not $ctx.Process.HasExited) ("V3: undo (text '{0}')" -f $u)

    $redos = Count-TraceLines $tracePath '\[content\] redo '
    Post-TestCommand-Redo -Hwnd $ctx.Hwnd
    $r = Last-EditText "redo"
    $results += Report (((Count-TraceLines $tracePath '\[content\] redo ') -eq $redos + 1) -and ($null -ne $r) -and
                        $r.Contains("abc") -and -not $ctx.Process.HasExited) ("V4: redo (text '{0}')" -f $r)

    $results += Report (Leave-DontSave) "V5: Don't save returns to Design"

    # ════════════════════════════════════════════════════════════════
    # CLUSTER B -- main, then alerts with no residue
    # ════════════════════════════════════════════════════════════════
    DblClick-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "main"
    $mainOk = In-Content "main"
    if ($mainOk) {
        Type-IntoFirstItem -Hwnd $ctx.Hwnd -TracePath $tracePath -Text "MMM"
        $mainOk = (Count-TraceLines $tracePath '\[content\] \S+ sel=\d+ caret=\d+ dirty=1 .*text="[^"]*MMM') -gt 0
        $mainOk = (Leave-DontSave) -and $mainOk
    }
    $results += Report $mainOk "V6: main session typed and dropped"

    DblClick-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "alerts"
    $m = Get-EditorMode -TracePath $tracePath
    $results += Report (In-Content "alerts") ("V7: double-click enters Content on '{0}'" -f $(if ($m) { $m.Zone } else { "" }))

    $before = Count-TraceLines $tracePath '\[content\] \S+ sel=\d+ caret=\d+ dirty=1 '
    Type-IntoFirstItem -Hwnd $ctx.Hwnd -TracePath $tracePath -Text "Q"
    $t = Select-String -Path $tracePath -Pattern '\[content\] \S+ sel=\d+ caret=\d+ dirty=1 .*text="([^"]*)"' | Select-Object -Last 1
    $text = if ($t) { $t.Matches[0].Groups[1].Value } else { $null }
    $edited = (Count-TraceLines $tracePath '\[content\] \S+ sel=\d+ caret=\d+ dirty=1 ') -gt $before
    $results += Report ($edited -and ($null -ne $text) -and $text.Contains("Q") -and -not $text.Contains("MMM") -and
                        -not $ctx.Process.HasExited) ("V8: alerts text '{0}' has no 'MMM'" -f $text)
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
