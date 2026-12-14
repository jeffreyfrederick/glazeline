# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE -- focus-without-edit-doesn't-draft (STANDING SCENARIO).
#
# WHY THIS IS PERMANENT: this is the THIRD time we've patched the no-op-drafting class.
#   1. bb568e2       -- numeric noop-as-success for fade-font-scroll + layout-child
#      branches.
#   2. Q3 Branch 3   -- extended noop-as-success to root-container.
#   3. THIS SLICE    -- bufferDirty as the PRIMARY commit gate, replacing value-comparison
#      as the no-op detection mechanism. Value comparison misses fields whose seed comes
#      from a RESOLVED display value (layout-child SizeW with hasWidth=false displays
#      solver-derived width but stores 0 → seed≠stored → mutated=1 on pure focus+flush).
#      bufferDirty fixes the category by capturing the user invariant directly: "did the
#      user actually type?"
#
# The first two patches were value-comparison instances; each missed a branch. THIS
# scenario gates the class itself — focus-no-type must never produce mutated=1,
# override-created, or any draft-producing trace, regardless of field type, parent layout,
# or stored-vs-display divergence.
#
# V-GATE PLAN:
#   V1: layout-child SizeW (Column parent, hasWidth=false) — the reported bug. main.size.w
#       displays solver-derived width; lc->hasWidth=false. Pre-fix: focus+flush → mutated=1
#       (latent draft). Post-fix: branch=no-edit committed=1 mutated=0.
#
#   V2: layout-child SizeH (Column parent main-axis with hasSize=true). Sanity: even fields
#       with the "obvious" seed-matches-stored contract must not mutate on focus-only.
#       Asserts no mutated=1 on a pure focus+flush.
#
#   V3: effects-num latent class (the !haveOverride && current==newVal case the diagnosis
#       identified). Click OverlayOpacity on a zone with no overlay override. Buffer seeds
#       with default opacity. Pre-fix: focus+flush would create the override even with no
#       typing (current==newVal && !haveOverride falls through). Post-fix: bufferDirty
#       short-circuits before the override allocator runs. NO effects-override-created
#       emit, NO mutated=1.
#
#   V4: positive control (NON-SUPPRESSION). Click SizeW, type a NEW value, click away.
#       mutated=1 MUST fire (proves bufferDirty doesn't over-suppress real edits — the
#       critical correctness check). This is the same shape as the no-op-dirties
#       non-suppression check.
#
#   V5: no override-created refute on the V3 path (independent of V3's commit-line refute —
#       guards against a future create-on-edit refactor that bypasses the commit path).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "focus_no_edit_doesnt_draft"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

# Profile 1 (column layout, main + footer):
#   - main.size.w: Column parent → lc->hasWidth=false, displays resolved
#     width from solver. THE REPRODUCING CASE.
#   - main.overlay: has overlay override pre-configured (opacity=0.98)
#     — for V3 we need a zone with NO overlay override. footer has no
#     overlay configured, so footer.OverlayOpacity reproduces the latent
#     !haveOverride class.
$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowH 1200

$results = @()

try {
    # ── Select main zone (Column child of root in Profile 1). ──────
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → root container
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → main
    Start-Sleep -Milliseconds 400

    # ─── V1: layout-child SizeW focus+flush, no typing ─────────────
    # The reported bug. Click SizeW, click away (forces FlushOnFocusChange).
    $rW = Get-FieldRect -TracePath $tracePath -FieldId "SizeW" -Zone "main"
    if ($null -eq $rW) { throw "V1 setup: SizeW rect never emitted for main" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rW
    Start-Sleep -Milliseconds 200
    # Click outside the inspector (canvas area) to trigger flush.
    Click-At -Hwnd $ctx.Hwnd -X 200 -Y 200
    Start-Sleep -Milliseconds 400
    # Expect: no-edit short-circuit fired (committed=1 mutated=0 noop=1
    # via the universal branch).
    $results += Expect-Trace $tracePath `
        'commit field=SizeW.*branch=no-edit committed=1 mutated=0 noop=1' "V1"
    # Refute: no mutated=1 on SizeW (the bug's signature).
    $results += Refute-Trace $tracePath `
        'commit field=SizeW.*mutated=1' "V1-refute"

    # ─── V2: layout-child SizeH focus+flush, no typing ─────────────
    # Reselect main (the outside-inspector click cleared selection).
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → root
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → main
    Start-Sleep -Milliseconds 400
    $rH = Get-FieldRect -TracePath $tracePath -FieldId "SizeH" -Zone "main"
    if ($null -eq $rH) { throw "V2 setup: SizeH rect never emitted for main" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rH
    Start-Sleep -Milliseconds 200
    Click-At -Hwnd $ctx.Hwnd -X 200 -Y 200
    Start-Sleep -Milliseconds 400
    $results += Expect-Trace $tracePath `
        'commit field=SizeH.*branch=no-edit committed=1 mutated=0 noop=1' "V2"
    $results += Refute-Trace $tracePath `
        'commit field=SizeH.*mutated=1' "V2-refute"

    # ─── V3: effects-num latent !haveOverride && current==newVal ───
    # Select footer (debug[2] in Profile 1: two ']' from current state). Profile 1's footer
    # has NO overlay override configured, so opening the Overlay section + clicking
    # OverlayOpacity tests the latent !haveOverride class. Buffer seeds with default
    # opacity (1.0); pre-fix the focus+flush would CREATE the overlay override.
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → root
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → main
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → footer
    Start-Sleep -Milliseconds 400
    $hOverlay = Get-HeaderRect -TracePath $tracePath -Key "effects.overlay"
    if ($null -eq $hOverlay) { throw "V3 setup: effects.overlay header never emitted for footer" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $hOverlay
    Start-Sleep -Milliseconds 300
    $rOpacityFooter = Get-FieldRect -TracePath $tracePath -FieldId "OverlayOpacity" -Zone "footer"
    if ($null -eq $rOpacityFooter) { throw "V3 setup: footer OverlayOpacity rect never emitted" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rOpacityFooter
    Start-Sleep -Milliseconds 200
    Click-At -Hwnd $ctx.Hwnd -X 200 -Y 200
    Start-Sleep -Milliseconds 400
    # NOTE: commit trace lines don't include zone (only field/buffer/profile/
    # branch/committed/mutated/noop). The scenario only ever clicks
    # OverlayOpacity once (on footer), so an unqualified pattern is
    # unambiguous. Zone filtering happens implicitly via the only-once
    # gesture. focus-enter and cancel lines DO carry zone — that's where
    # V5-refute's effects-override-created pattern keeps zone="footer".
    $results += Expect-Trace $tracePath `
        'commit field=OverlayOpacity.*branch=no-edit committed=1 mutated=0 noop=1' "V3"
    $results += Refute-Trace $tracePath `
        'commit field=OverlayOpacity.*mutated=1' "V3-refute"

    # ─── V4: positive control — real edit MUST still draft ─────────
    # Critical non-suppression check. Reselect main, click SizeW, TYPE
    # a real new value, click away. mutated=1 MUST fire (proves
    # bufferDirty correctly toggles true on actual keystrokes and
    # doesn't over-suppress real edits).
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → root
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → main
    Start-Sleep -Milliseconds 400
    $rW2 = Get-FieldRect -TracePath $tracePath -FieldId "SizeW" -Zone "main"
    Click-Field -Hwnd $ctx.Hwnd -Rect $rW2
    Start-Sleep -Milliseconds 200
    # Type "1" — append (caret at end of seed). bufferDirty=true.
    Type-Text -Hwnd $ctx.Hwnd -Text "1"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Start-Sleep -Milliseconds 400
    # mutated=1 fires via layout-child branch (real change committed).
    $results += Expect-Trace $tracePath `
        'commit field=SizeW.*branch=layout-child committed=1 mutated=1 noop=0' "V4-positive"

    # ─── V5: independent override-created refute on V3's path ──────
    # Defense-in-depth — if a future create-on-edit refactor bypasses
    # the commit path (e.g., allocates on focus), V3's refute wouldn't
    # catch it. This refutes the effects-override-created trace
    # directly across the entire run for the footer/overlay slot.
    $results += Refute-Trace $tracePath `
        'effects-override-created field=OverlayOpacity.*zone="footer"' "V5-refute"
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
    Write-Output "  Focus-without-edit gate GREEN: bufferDirty short-circuits"
    Write-Output "  every no-typing commit BEFORE any branch dispatch, including"
    Write-Output "  the layout-child resolved-seed class (V1), the analogous SizeH"
    Write-Output "  case (V2), and the effects-num !haveOverride latent class (V3+V5)."
    Write-Output "  Positive control (V4) proves real edits still mutate."
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
