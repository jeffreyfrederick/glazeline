# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE -- prefix-inside-field editing (STANDING SCENARIO).
#
# WHY THIS GATE: of the design-system arc adds prefix-inside-field mode for the four
# short-glyph numerics (X/Y/W/H). The label glyph renders INSIDE the lozenge as a
# fixed-width prefix; the editable value region starts AFTER the slot. X+Y and W+H pair
# into two-per-row half-width lozenges.
#
# The load-bearing invariant: the prefix offset (kFieldPrefixSlotW) MUST appear in all four
# x-position paths inside the prefix lambda (unfocused draw origin, focused draw
# text/caret/selection, hit-test interiorL, maxwidth/interiorW) plus the drag-select
# handler must route to the prefix hit-test variant. Any miss → clicks / caret / selection
# land offset by the slot width. This scenario gates that invariant directly via behavior
# assertions on focused-state clicking, caret positioning, and pair-row hit resolution.
#
# V-GATE PLAN (trace-only):
#   V1: SizeW field-rect is wide enough for four digits (at least 72 px).
#   V2: SizeH sits under SizeW in the same column (Width and Height are matching rows).
#   V3: SizeW / SizeH have no letter slot since the rows got Width / Height labels. A
#       focused re-click 4 px in (before the text inset) gives caret=0; V3b: one 24 px in
#       (where the old W slot was) lands on the digits, caret > 0, so the hit test and the
#       drawn text agree that no slot is left.
#   V4: Click in the value region of SizeW (Click-Field center, well past the prefix slot)
#       → focus-enter fires. Then type "5" + Enter → commit fires with mutated=1. Smoke
#       check that the value region is clickable + editable end-to-end with the new layout.
#   V5: Click SizeH (right half of the W/H row) → focus-enter field=SizeH. Validates
#       two-fields-per-row hit resolution — a click in the right half routes to the right
#       field id.
#   V6: After V4's type+commit, the committed buffer contains the typed "5" character.
#       mutated=1 confirms the edit landed.
#   V7: Refute any commit on the four prefix field ids whose buffer contains a prefix glyph
#       (X/Y/W/H). The prefix MUST NEVER enter the editable buffer — it's draw-time
#       decoration outside the s_edit.buffer string. This is the strongest assertion
#       against accidental prefix-in-buffer leakage.
#   V9: Refute any field-rect emit for PositionX. position.x/y are Disabled
#       (posEditable=false) and MUST NOT publish hit rects — clicking them is a no-op by
#       design. (V8 + V10 — selection-rect and pulse-state assertions — deferred to
#       interactive spot-check per the audit confirmation.)
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "prefix_field_editing"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

# Profile 1 (column root → main + footer). Default window size 1920×600
# gives main an auto-resolved size (column parent, hasWidth=false →
# solver-derived width). That's intentional: SizeW becomes the
# canonical editable prefix-mode field on a layout-child.
$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath

$results = @()

try {
    # ── Select main zone (Column child of root in Profile 1). ──────
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → root container
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → main
    Sync-Editor -Hwnd $ctx.Hwnd

    # main's width is Fill; W shows only for a Fixed width (2c step 5). Make it Fixed.
    $rFixed = Get-SegmentRect -TracePath $tracePath -FieldId "WidthKind" -Choice "Fixed" -Zone "main"
    if ($null -eq $rFixed) { throw "setup: Width Fixed segment never emitted for main" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rFixed
    Sync-Editor -Hwnd $ctx.Hwnd

    # ─── V1: SizeW field-rect width = paired half-pair geometry ────
    # cxW ≈ 264 px (300-px panel minus 16 left pad minus 20 right
    # scroll-gutter), kInspectorPairGap = 8. halfW = (264 - 8)/2 = 128.
    # Allow ±4 px tolerance for any future panel-width tuning that
    # nudges cxW slightly without breaking the half-pair geometry.
    $rW = Get-FieldRect -TracePath $tracePath -FieldId "SizeW" -Zone "main"
    if ($null -eq $rW) { throw "V1 setup: SizeW rect never emitted for main" }
    # The SIZE card's number column takes what Fill / Fixed leaves: wide enough for 4 digits.
    $v1ok = ($rW.W -ge 72)
    if ($v1ok) { Write-Host "  V1 PASS  SizeW width=$($rW.W) at least 72 (number column)" }
    else       { Write-Host "  V1 FAIL  SizeW width=$($rW.W) under 72 -- the number column is too narrow" }
    $results += $v1ok

    # ─── V2: SizeH under SizeW, same column (matching rows) ─
    $rH = Get-FieldRect -TracePath $tracePath -FieldId "SizeH" -Zone "main"
    if ($null -eq $rH) { throw "V2 setup: SizeH rect never emitted for main" }
    $v2ok = ($rH.X -eq $rW.X) -and ($rH.W -eq $rW.W) -and ($rH.Y -gt $rW.Y)
    if ($v2ok) { Write-Host "  V2 PASS  SizeH under SizeW in the same column (x=$($rH.X), matching rows)" }
    else       { Write-Host "  V2 FAIL  SizeH x=$($rH.X) w=$($rH.W) y=$($rH.Y) vs SizeW x=$($rW.X) w=$($rW.W) y=$($rW.Y) -- rows don't match" }
    $results += $v2ok

    # ─── V4 (PRE-V3): focus SizeW so V3's re-click triggers focus-
    #     reclick with the hit-test-computed caret. Click value center
    #     (Click-Field default) → enters focus, runs hit-test silently.
    Click-Field -Hwnd $ctx.Hwnd -Rect $rW
    Sync-Editor -Hwnd $ctx.Hwnd
    $v4_enter_ok = (Select-String -Path $tracePath `
                       -Pattern 'focus-enter field=SizeW' -Quiet)
    if ($v4_enter_ok) { Write-Host "  V4a PASS  focus-enter field=SizeW (value-region click)" }
    else              { Write-Host "  V4a FAIL  no focus-enter for SizeW -- click missed the value region" }
    $results += $v4_enter_ok

    # ─── V3: SizeW and SizeH have no letter slot (the rows are labeled Width and Height),
    #     so the number starts at the field's text inset. Re-click 4 px in, before the
    #     inset: the hit test clamps to caret=0. The re-click emits `focus-reclick caret=N`.
    #     Match the LATEST one. Wrap in @() so a single match stays an array.
    function Get-LastReclickCaret {
        $lines = @(Get-Content $tracePath | Where-Object { $_ -match 'focus-reclick field=SizeW' })
        if ($lines.Count -eq 0) { return $null }
        # "caret=N prev-caret=": the leading caret= is the post-hit-test value.
        if ($lines[-1] -match 'caret=(\d+) prev-caret=') { return [int]$Matches[1] }
        return $null
    }
    Click-At -Hwnd $ctx.Hwnd -X ($rW.X + 4) -Y ($rW.Y + [int]($rW.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $c3 = Get-LastReclickCaret
    $v3ok = ($null -ne $c3) -and ($c3 -eq 0)
    if ($v3ok) { Write-Host "  V3 PASS  click before the text inset: caret=0" }
    else       { Write-Host "  V3 FAIL  click before the text inset: caret=$c3 (expected 0)" }
    $results += $v3ok

    # ─── V3b: Re-click 24 px in, where the W letter's slot used to be: it now lands on the
    #     digits (caret > 0). A slot left in the hit test (or drawn but not hit-tested)
    #     would clamp it to 0 or offset it from the drawn text.
    Click-At -Hwnd $ctx.Hwnd -X ($rW.X + 24) -Y ($rW.Y + [int]($rW.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $c3b = Get-LastReclickCaret
    $v3b_ok = ($null -ne $c3b) -and ($c3b -gt 0)
    if ($v3b_ok) { Write-Host "  V3b PASS  click 24 px in lands on the digits: caret=$c3b" }
    else         { Write-Host "  V3b FAIL  click 24 px in: caret=$c3b (expected > 0: no letter slot)" }
    $results += $v3b_ok

    # ─── V4 (commit half): re-click value region, replace with "500", commit. (Appending
    #     a digit to a full-width Fixed width is clamped back to the same width: no change.)
    Click-Field -Hwnd $ctx.Hwnd -Rect $rW
    Press-Key -Hwnd $ctx.Hwnd -Vk 0x23   # End: the reclicks above left the caret mid-number
    for ($i = 0; $i -lt 6; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk 0x08 }
    Type-Text -Hwnd $ctx.Hwnd -Text "500"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $v4b_ok = Expect-Trace $tracePath `
        'commit field=SizeW.*mutated=1' "V4b"
    $results += $v4b_ok

    # ─── V6: a commit fired (covered by V4b). Explicit positive: the
    #     commit's buffer contains the typed "5" character. Searches
    #     for any commit on SizeW whose buffer has a 5.
    $v6ok = Expect-Trace $tracePath `
        'commit field=SizeW buffer="[^"]*5[^"]*"' "V6"
    $results += $v6ok

    # ─── V5: Click SizeH center → focus-enter SizeH (NOT SizeW). The
    #     right-half hit resolution: SizeH's published rect is in the
    #     right half of the W/H row; clicking its center routes to
    #     the right field id.
    # First flush the current edit (V4's focus on SizeW) so the next
    # focus-enter unambiguously comes from this V5 click. Escape
    # cancels without commit; we already committed in V4, so the
    # buffer is empty / re-seeded on next click.
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd
    # Re-fetch the SizeH rect after the V4 commit (the commit may
    # have re-rendered; trace appends, so latest rect is current).
    $rH2 = Get-FieldRect -TracePath $tracePath -FieldId "SizeH" -Zone "main"
    if ($null -eq $rH2) { throw "V5 setup: SizeH rect never re-emitted after V4 commit" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rH2
    Sync-Editor -Hwnd $ctx.Hwnd
    # Latest focus-enter on the trace MUST be SizeH (not SizeW). @()
    # forces array shape so [-1] indexes the last element (not the last
    # character of a collapsed-to-string single match).
    $enters = @(Get-Content $tracePath |
                Where-Object { $_ -match 'focus-enter field=(SizeW|SizeH)' })
    $v5ok = $false
    if ($enters.Count -gt 0) {
        $lastEnter = $enters[-1]
        $v5ok = ($lastEnter -match 'focus-enter field=SizeH')
        if ($v5ok) { Write-Host "  V5 PASS  latest focus-enter = SizeH (right-half hit routes to right field)" }
        else       { Write-Host "  V5 FAIL  latest focus-enter = SizeW (right-half click landed in wrong field)" }
    } else {
        Write-Host "  V5 FAIL  no focus-enter emit for SizeW or SizeH after V5 click"
    }
    $results += $v5ok

    # ─── V7: refute that ANY commit on the four prefix field ids
    #     contains a prefix glyph (X/Y/W/H) in its buffer. The
    #     prefix is render-time decoration; it MUST NEVER enter the
    #     editable s_edit.buffer string. Strongest assertion against
    #     "I accidentally rolled the prefix into the buffer."
    $results += Refute-Trace $tracePath `
        'commit field=(PositionX|PositionY|SizeW|SizeH) buffer="[^"]*[XYWH][^"]*"' "V7"

    # ─── V9: refute any field-rect emit for PositionX. The position
    #     pair is rendered as Disabled (posEditable=false), so the
    #     prefix lambda's `if (enabled)` gate suppresses the
    #     s_fieldHits push AND its InspectorTraceFieldRect emit.
    #     A field-rect emit on PositionX would mean we accidentally
    #     published the hit rect for a display-only field.
    $results += Refute-Trace $tracePath `
        'field-rect field=PositionX' "V9"
}
finally {
    Stop-Editor -Ctx $ctx
}

# ── Summary ────────────────────────────────────────────────────────
Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    exit 1
}
