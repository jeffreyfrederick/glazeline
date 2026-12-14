# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE -- Inspector scenario template.
#
# COPY this file to f33_<sub_id>_<short_name>.ps1 (or similar), fill in the inputs +
# assertions, run from tests/. Exits 0 on all-PASS, 1 on any-FAIL.
#
# Pattern per V-gate (one trace assertion per V):
#   $v1 = Expect-Trace $ctx.TracePath "regex-of-trace-line" "V1"
# OR:
#   $v1 = Refute-Trace $ctx.TracePath "regex-that-must-not-appear" "V1"
#
# See _helpers.ps1 for the full helper surface (Boot-Editor / Stop-Editor / Get-FieldRect /
# Click-At / Click-Field / Press-Key / Type-Text / Expect-Trace / Refute-Trace).
#
# COMMON GOTCHAS:
#   * Get-FieldRect returns $null if the field never rendered. Either the wrong field id,
#     or the field was off-screen / collapsed section / disabled (no hit-rect publish).
#     Inspect the trace file to see what fields DID get rendered.
#   * Posting WM_CHAR for special chars (digits work; for arrows / Tab use Press-Key with
#     the VK_* constants).
#   * Settings.json is restored on tear-down via the try/finally. If the harness crashes
#     between Boot-Editor and Stop-Editor, the dev's settings.json may be left as
#     `{"profile":"<...>"}` -- the editor reloads cleanly from any valid profile name so
#     it's non-fatal but worth being aware of.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "template_scenario"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath

# ── Per-scenario inputs + assertions. Replace the stubs below. ────────
# Collect V-gate results into $results so the summary at the bottom
# can compute all-pass vs any-fail.
$results = @()

try {
    # ── Inputs (example shape) ───────────────────────────────────
    # Click-At -Hwnd $ctx.Hwnd -X 400 -Y 300        # select on canvas
    # Start-Sleep -Milliseconds 400                 # wait for inspector
    # $rect = Get-FieldRect -TracePath $tracePath -FieldId "SizeW"
    # Click-Field -Hwnd $ctx.Hwnd -Rect $rect       # focus the field
    # Type-Text -Hwnd $ctx.Hwnd -Text "240"         # type new value
    # Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN      # commit

    # ── Assertions (example shape) ───────────────────────────────
    # $results += Expect-Trace $tracePath "field-rect field=SizeW" "V1"
    # $results += Expect-Trace $tracePath "focus-enter field=SizeW" "V2"
    # $results += Expect-Trace $tracePath "commit field=SizeW.*committed=true.*mutated=true" "V3"
}
finally {
    Stop-Editor -Ctx $ctx
}

# ── Summary ────────────────────────────────────────────────────────
Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) {
    Write-Output "  (no V-gates defined -- this is the empty template)"
    exit 0
}
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    exit 1
}
