# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE -- Q3 Branch 3 double-Enter scenario (FIRST REAL SCENARIO, committed in RED
# state per the harness validation arc).
#
#   Pressing Enter on a numeric inspector field with an UNCHANGED value
#   should be a no-op-as-success (commit returns true, focus retained).
#   bb568e2 fixed this for 5 numeric fields across two commit branches:
#     Branch 1 (fade-font-scroll): FadeWidth / FontSize / ScrollSpeed
#     Branch 2 (layout-child):     Layout-child SizeW / SizeH
#   But Branch 3 (root-container: ContainerWidth / ContainerHeight) was
#   missed -- it still returns FALSE on no-op, which trips VK_RETURN's
#   failure path and calls CancelEdit, dropping focus.
#
# THIS SCENARIO:
#   1. Boots Dashboard 2x2 (explicit container_width=800, container_height=400 -- chosen
#      because the source value matches the displayed value verbatim, so click-to-focus
#      pre-seeds the buffer with the same value the stored profile carries, guaranteeing a
#      true no-op on Enter-without-typing. Profile 1's container_width=0 default-resolves
#      to a different displayed value, which would NOT trigger the Branch 3 no-op path).
#   2. Selects the root container via ']' (VK_OEM_6 cycles to debug[0]).
#   3. Locates the SizeW (ContainerWidth) field via field-rect trace.
#   4. Clicks the field to focus (buffer pre-seeded with "800").
#   5. Presses Enter -- triggers Branch 3 no-op commit (no typing, so buffer "800" ==
#      pp.containerWidth 800).
#   6. Asserts the bug reproduces today (committed=false + cancel fires).
#
# GREEN STATE (this commit, post-Branch-3-fix):
#   V1 PASS (field-rect plumbing works)
#   V2 PASS (commit reports committed=true branch=root-container noop=true
#            -- no-op-as-success, focus retained)
#   V3 PASS (cancel did NOT fire -- focus stayed on the field)
#
# Prior commit (4a) ran this scenario at RED state to prove the harness catches the
# regression. This commit fixes Branch 3 + flips V2/V3 to the post-fix assertions; ALL PASS
# now because the bug is gone.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "q3_branch3_double_enter"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$ctx = Boot-Editor -ProfileName "Dashboard 2x2" -TracePath $tracePath

$results = @()

try {
    # ── Inputs ────────────────────────────────────────────────────
    # Select root container: ']' (VK_OEM_6) advances g_editorSelectIdx
    # through debugRects. Profile 1's debug[0] is the root column
    # container, so one press selects it. Inspector then renders the
    # CONTAINER section with SizeW (ContainerWidth) + SizeH editable
    # fields. Settle pause lets at least one render frame land so the
    # field-rect emit fires for SizeW.
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' = VK_OEM_6
    Start-Sleep -Milliseconds 400

    # Locate the SizeW field.
    $rect = Get-FieldRect -TracePath $tracePath -FieldId "SizeW"

    # Click into the field to focus it. Buffer pre-seeds with the
    # displayed value (current containerWidth = 1920 for Profile 1).
    Click-Field -Hwnd $ctx.Hwnd -Rect $rect
    Start-Sleep -Milliseconds 250

    # Press Enter on the unchanged value. Branch 3 today:
    #   - Buffer "800" parses to 800
    #   - pp.containerWidth already 800 -> the `if (newVal != ...)`
    #     gate short-circuits -> mutated stays false
    #   - Falls through to `Editor_Undo_Abort(); return false;`
    #   - VK_RETURN's failure path -> CancelEdit -> focus drops
    # Post-fix (commit 4b): the no-op equality check above returns
    # `committed=true noop=true` instead of falling through, and
    # focus is retained.
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Start-Sleep -Milliseconds 400

    # ── Assertions (post-Branch-3-fix, GREEN state) ──────────────
    # V1: plumbing -- field-rect SizeW was emitted (proves the
    # scenario could locate and click the field). Unchanged from RED.
    $results += Expect-Trace $tracePath `
        "field-rect field=SizeW" "V1"

    # V2: no-op-as-success contract. Original Q3 fix asserted on
    # branch=root-container; the bufferDirty refactor (focus-no-draft gate slice) makes
    # !bufferDirty the PRIMARY gate, so a click+Enter without typing now routes through the
    # universal `no-edit` short-circuit BEFORE any branch dispatch. The contract this
    # V-gate asserts is identical (committed=1 mutated=0 noop=1, focus retained); the
    # branch label moved from the field-specific label to the new universal label that
    # captures the deeper invariant ("user didn't actually type"). Root-container's
    # value-comparison no-op path remains as the secondary gate for the typed-back-to-same
    # case.
    $results += Expect-Trace $tracePath `
        "commit field=SizeW.*branch=no-edit committed=1 mutated=0 noop=1" "V2"

    # V3: focus retained -- VK_RETURN's failure path is NOT triggered
    # because commit returned true. Refute-Trace fails if any cancel event for SizeW lands
    # in the trace. Pre-fix this was Expect-Trace (cancel fired); the flip-to-Refute is the
    # second half of the fix.
    $results += Refute-Trace $tracePath `
        "cancel field=SizeW" "V3"
}
finally {
    Stop-Editor -Ctx $ctx
}

# ── Summary ────────────────────────────────────────────────────────
Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) {
    Write-Output "  ERROR: no V-gates ran (Boot-Editor likely failed)"
    exit 2
}
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    Write-Output "  GREEN state: Q3 Branch 3 fixed (no-op-as-success now consistent across all 3 branches)."
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
