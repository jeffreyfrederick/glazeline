# ──────────────────────────────────────────────────────────────────────
# content_cancel -- leaving Content mode with "Don't save" drops the edits.
#
# Three cycles on zone "main", each entered by a double-click in Design and edited:
#   cycle 1 -- Design, Don't save
#   cycle 2 -- closing the window (WM_CLOSE) asks first; Cancel keeps the edits and stays
#              in Content mode; then Design, Don't save
#   cycle 3 -- Design, Don't save again, after the cancelled close, to confirm the
#              session is reusable
#
# PROFILE: Profile 3. Real default view: -AutoFit -NoOverlay. The fixture content.gzl is
# restored at the end.
#
#   V1-V3 = cycle 1: enters Content on main / typing marks it changed / Don't save: back in
#           Design, edits rolled back, content.gzl unchanged
#   V4-V7 = cycle 2: enters Content on main / WM_CLOSE + Cancel: still in Content, edits
#           kept, process alive / Don't save: back in Design, rolled back, file unchanged
#   V8-V10 = cycle 3: same as cycle 1; process alive at the end
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "content_cancel"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$contentPath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\content.gzl"))
$WM_CLOSE     = 0x0010
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function In-Content([string]$zone) {
    $m = Get-EditorMode -TracePath $tracePath
    return ($null -ne $m) -and $m.Mode -eq "Content" -and $m.Zone -eq $zone
}
function File-Unchanged {
    return [System.Linq.Enumerable]::SequenceEqual([byte[]]$script:contentBackup,
                                                   [byte[]][System.IO.File]::ReadAllBytes($contentPath))
}
function Dirty-With([string]$text) {
    return (Count-TraceLines $tracePath ('\[content\] \S+ sel=\d+ caret=\d+ dirty=1 .*text="[^"]*' + $text)) -gt 0
}
# Design, then Tab to Don't save and Enter. True when back in Design with the edits rolled
# back and content.gzl untouched.
function Leave-DontSave {
    $designs   = Count-TraceLines $tracePath '\[editor\] mode=Design'
    $rollbacks = Count-TraceLines $tracePath '\[content\] rolled-back '
    Click-EditorMode -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Design"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_TAB
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $ok = ((Count-TraceLines $tracePath '\[editor\] mode=Design') -eq $designs + 1) -and
          ((Count-TraceLines $tracePath '\[content\] rolled-back ') -eq $rollbacks + 1) -and
          (File-Unchanged)
    Sync-Editor -Hwnd $ctx.Hwnd   # zone rects settle back on the canvas
    return $ok
}
function Enter-AndType([string]$text) {
    DblClick-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "main"
    $entered = In-Content "main"
    if ($entered) { Type-IntoFirstItem -Hwnd $ctx.Hwnd -TracePath $tracePath -Text $text }
    return $entered
}

$contentBackup = [System.IO.File]::ReadAllBytes($contentPath)
$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath -WindowW 1600 -WindowH 1000 -AutoFit -NoOverlay
try {
    # ── cycle 1 ──────────────────────────────────────────────────────
    $results += Report (Enter-AndType "xyz") "V1: cycle 1 enters Content on main"
    $results += Report (Dirty-With "xyz") "V2: cycle 1 typing marks the content changed"
    $results += Report (Leave-DontSave) "V3: cycle 1 Don't save drops the edits"

    # ── cycle 2: WM_CLOSE asks first; Cancel stays ───────────────────
    $results += Report (Enter-AndType "uvw") "V4: cycle 2 enters Content on main"
    $rollbacks = Count-TraceLines $tracePath '\[content\] rolled-back '
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_CLOSE, [IntPtr]0, [IntPtr]0) | Out-Null
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd
    $stayed = (-not $ctx.Process.HasExited) -and (In-Content "main") -and
              ((Count-TraceLines $tracePath '\[content\] rolled-back ') -eq $rollbacks) -and (Dirty-With "uvw")
    $results += Report $stayed "V5: cycle 2 close + Cancel keeps the edits in Content mode"
    $results += Report (File-Unchanged) "V6: cycle 2 nothing written by the cancelled close"
    $results += Report (Leave-DontSave) "V7: cycle 2 Don't save drops the edits"

    # ── cycle 3 ──────────────────────────────────────────────────────
    $results += Report (Enter-AndType "rst") "V8: cycle 3 enters Content on main"
    $results += Report (Dirty-With "rst") "V9: cycle 3 typing marks the content changed"
    $results += Report ((Leave-DontSave) -and -not $ctx.Process.HasExited) "V10: cycle 3 Don't save; process alive"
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
