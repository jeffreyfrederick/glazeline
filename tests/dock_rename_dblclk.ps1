# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — dock_rename_dblclk.
#
# Promotion of the v6 Bug-4 crash harness into the suite. This scenario exercises BOTH
# end-to-end:
#   rename a zone → Enter → dblclk the renamed zone → dock should
#   warp open with the renamed zone's title and stay alive.
#
# The vacuous-gate lesson is baked in: this scenario proves the c2 code path was REACHED,
# not just that no crash was observed.
#
# V-GATES:
#   V1 = Discovery click selects zone='main' on the canvas (canvas viewport varies per
#        profile + window dims; we spray a candidate grid and read the inspector trace for
#        the click that landed on 'main').
#   V2 = Rename main → main_test via inspector ZoneId field commits (trace shows commit
#        field=ZoneId mutated=1).
#   V3 = Post-rename, inspector field-rect emits for the renamed zone (zone="main_test") —
#        confirms consumer audit fix kept the layout coherent.
#   V4 = Dblclk at the SAME canvas coord opens the dock with title "Edit content —
#        main_test" — the provable-hit Bug-4 regression assertion (would crash on the v6
#        empirical gate).
#   V5 = Process is still alive 3 s after dock-open — the deferred-crash window the
#        original stack-walked in (main.cpp g_rt->EndDraw flushing a poisoned sub-RT
#        command list).
#
# PROFILE: Profile 3 — its "main" zone (role="customer_view") binds to content.scl's
# "customer_view" content zone via the role-match fallback. Profile 1's "main"
# (role="main") has no content binding, so AttachToDock would return false and the dblclk
# would silently no-op — exactly the v5 vacuity vector (a).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "dock_rename_dblclk"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath

$EXPECTED_TITLE_FRAGMENT = "main_test"
$results = @()

try {
    # ── V1: discovery — find click that selects 'main' ────────────────
    $coord = Discover-CanvasLeaf -MainHwnd $ctx.Hwnd -TracePath $tracePath -ZoneName "main"
    $v1 = $null -ne $coord
    if ($v1) {
        Write-Host ("  V1 PASS  discovery selected 'main' at ({0},{1})" -f $coord.X, $coord.Y)
    } else {
        Write-Host "  V1 FAIL  no click in the discovery grid selected zone='main' on Profile 3"
    }
    $results += $v1
    if (-not $v1) { throw "V1 INFRA — cannot proceed without a known 'main' click coord" }

    # ── V2: rename main → main_test via inspector ────────────────────
    $renameRect = Get-FieldRect -TracePath $tracePath -FieldId "ZoneId" -Zone "main"
    if ($null -eq $renameRect) { throw "V2 INFRA — ZoneId field-rect for 'main' disappeared between discovery and rename" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $renameRect
    Start-Sleep -Milliseconds 400
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_END
    for ($j = 0; $j -lt 16; ++$j) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
    Type-Text -Hwnd $ctx.Hwnd -Text $EXPECTED_TITLE_FRAGMENT
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Start-Sleep -Milliseconds 800

    $v2 = Expect-Trace $tracePath ("commit field=ZoneId buffer=`"" + $EXPECTED_TITLE_FRAGMENT + "`".*committed=1 mutated=1") "V2"
    $results += $v2

    # ── V3: post-rename inspector reflects renamed zone ──────────────
    Start-Sleep -Milliseconds 400
    $postRect = Get-FieldRect -TracePath $tracePath -FieldId "ZoneId" -Zone $EXPECTED_TITLE_FRAGMENT
    $v3 = $null -ne $postRect
    if ($v3) { Write-Host ("  V3 PASS  inspector field-rect emitted for zone='{0}'" -f $EXPECTED_TITLE_FRAGMENT) }
    else     { Write-Host ("  V3 FAIL  no inspector field-rect for zone='{0}' after Enter" -f $EXPECTED_TITLE_FRAGMENT) }
    $results += $v3
    if (-not $v3) { throw "V3 INFRA — rename did not propagate; dblclk gate undefined" }

    # ── V4: dblclk at locked coord opens dock with right title ──────
    DblClick-At -Hwnd $ctx.Hwnd -X $coord.X -Y $coord.Y
    $dockHwnd = Wait-DockOpen -TimeoutMs 3000
    if ($dockHwnd -eq [IntPtr]::Zero) { throw "V4 INFRA — dock window never appeared after dblclk on the renamed zone" }
    $title = Get-DockTitle -Hwnd $dockHwnd
    $v4 = $title -match [regex]::Escape($EXPECTED_TITLE_FRAGMENT)
    if ($v4) { Write-Host ("  V4 PASS  dock title='{0}'" -f $title) }
    else     { Write-Host ("  V4 FAIL  dock title='{0}' missing '{1}'" -f $title, $EXPECTED_TITLE_FRAGMENT) }
    $results += $v4

    # ── V5: process survives the 3 s deferred-crash window ──────────
    Start-Sleep -Milliseconds 3000
    $v5 = -not $ctx.Process.HasExited
    if ($v5) { Write-Host "  V5 PASS  process alive 3 s post-dock-open (no deferred BeginDraw crash)" }
    else     { Write-Host ("  V5 FAIL  process exited within 3 s of dock-open (code {0})" -f $ctx.Process.ExitCode) }
    $results += $v5
}
finally {
    Stop-Editor -Ctx $ctx
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) {
    Write-Output "  ERROR: no V-gates ran"
    exit 2
}
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    Write-Output "  Bug 4 regression gate + Bug A consumer-audit gate GREEN."
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
