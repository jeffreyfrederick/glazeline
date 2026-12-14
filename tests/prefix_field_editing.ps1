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
#   V1: SizeW field-rect width matches the half-pair lozenge geometry (≈ 128 px, NOT the
#       old full-row ≈ 174 px). Catches "forgot to halve the rect."
#   V2: SizeH field-rect y == SizeW field-rect y (paired ROW: both fields on the same row
#       pitch). Catches "pair didn't pair."
#   V3: Click in the prefix region of SizeW (lozRect.left + 24 — well inside the 8 + 20 =
#       28 px prefix slot but past the early-pad clamp zone). After focus is already
#       established, this becomes a focus-reclick → caret=0. Distinguishes prefix-applied
#       (interiorL = +28 → layoutX = -4 → clamp to 0) from prefix-missing (interiorL = +8 →
#       layoutX = +16 → caret > 0 inside value digits). FAILS if the prefix offset is
#       missing from the hit-test path.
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
    Start-Sleep -Milliseconds 500

    # ─── V1: SizeW field-rect width = paired half-pair geometry ────
    # cxW ≈ 264 px (300-px panel minus 16 left pad minus 20 right
    # scroll-gutter), kInspectorPairGap = 8. halfW = (264 - 8)/2 = 128.
    # Allow ±4 px tolerance for any future panel-width tuning that
    # nudges cxW slightly without breaking the half-pair geometry.
    $rW = Get-FieldRect -TracePath $tracePath -FieldId "SizeW" -Zone "main"
    if ($null -eq $rW) { throw "V1 setup: SizeW rect never emitted for main" }
    $v1ok = ($rW.W -ge 120 -and $rW.W -le 140)
    if ($v1ok) { Write-Host "  V1 PASS  SizeW width=$($rW.W) within [120,140] (half-pair geometry)" }
    else       { Write-Host "  V1 FAIL  SizeW width=$($rW.W) outside [120,140] -- expected half-pair, got full-row?" }
    $results += $v1ok

    # ─── V2: SizeH field-rect y == SizeW field-rect y (paired row) ─
    $rH = Get-FieldRect -TracePath $tracePath -FieldId "SizeH" -Zone "main"
    if ($null -eq $rH) { throw "V2 setup: SizeH rect never emitted for main" }
    $v2ok = ($rH.Y -eq $rW.Y)
    if ($v2ok) { Write-Host "  V2 PASS  SizeH y=$($rH.Y) == SizeW y=$($rW.Y) (paired row)" }
    else       { Write-Host "  V2 FAIL  SizeH y=$($rH.Y) != SizeW y=$($rW.Y) -- not paired, separate rows" }
    $results += $v2ok

    # ─── V4 (PRE-V3): focus SizeW so V3's re-click triggers focus-
    #     reclick with the hit-test-computed caret. Click value center
    #     (Click-Field default) → enters focus, runs hit-test silently.
    Click-Field -Hwnd $ctx.Hwnd -Rect $rW
    Start-Sleep -Milliseconds 300
    $v4_enter_ok = (Select-String -Path $tracePath `
                       -Pattern 'focus-enter field=SizeW' -Quiet)
    if ($v4_enter_ok) { Write-Host "  V4a PASS  focus-enter field=SizeW (value-region click)" }
    else              { Write-Host "  V4a FAIL  no focus-enter for SizeW -- click missed the value region" }
    $results += $v4_enter_ok

    # ─── V3: Re-click in the PREFIX region of SizeW. The same-field
    #     re-click emits `focus-reclick caret=N` with N from the hit-
    #     test result. Prefix-applied → caret=0 (layoutX clamp).
    #     Prefix-MISSING → caret > 0 (lands on a value digit).
    #     Click at lozRect.left + 24 — last 4 px of prefix slot
    #     (slot = pad 8 + slot 20 = 28). Distinguishes the regression.
    $prefixClickX = $rW.X + 24
    $prefixClickY = $rW.Y + [int]($rW.H / 2)
    Click-At -Hwnd $ctx.Hwnd -X $prefixClickX -Y $prefixClickY
    Start-Sleep -Milliseconds 300
    # Match the LATEST focus-reclick caret value on SizeW. Wrap in @()
    # so a single-line match still returns a one-element array (without
    # @(), Where-Object collapses one match to a string and [-1] would
    # index the last character).
    $reclickLines = @(Get-Content $tracePath |
                      Where-Object { $_ -match 'focus-reclick field=SizeW' })
    $v3ok = $false
    if ($reclickLines.Count -gt 0) {
        $last = $reclickLines[-1]
        # Require "caret=0 prev-caret=" so the leading caret= captures the
        # post-hit-test value (not the prev-caret= suffix which is the
        # previous state). prev-caret can be any digit; we only care that
        # the new caret clamped to 0.
        if ($last -match 'caret=0 prev-caret=') {
            $v3ok = $true
            Write-Host "  V3 PASS  focus-reclick caret=0 (prefix region clamps to value start)"
        } else {
            if ($last -match 'caret=(\d+) prev-caret=') {
                Write-Host "  V3 FAIL  focus-reclick caret=$($Matches[1]) (expected 0 -- prefix offset missing from hit-test?)"
            } else {
                Write-Host "  V3 FAIL  unexpected reclick line shape: $last"
            }
        }
    } else {
        Write-Host "  V3 FAIL  no focus-reclick emit for SizeW -- click didn't register on focused field"
    }
    $results += $v3ok

    # ─── V3b: Re-click in the GAP zone (between the prefix slot and
    #     the value text). Per-field gap follow-up: numeric gap is
    #     4 px (text is 12). Numeric prefix slot is 20; with pad 8 +
    #     slot 20 = 28, gap occupies [28, 32], value-text origin at
    #     +32. Click at lozRect.left + 30 — 2 px into the 4-px gap.
    #     Gap-in-hit-test → layoutX = 30 - 32 = -2 → clamps caret=0.
    #     Gap-MISSING (or wrong per-field gap) → caret > 0 inside
    #     the value digits. Directly gates per-field gap routing
    #     through facet 3.
    $gapClickX = $rW.X + 30
    $gapClickY = $rW.Y + [int]($rW.H / 2)
    Click-At -Hwnd $ctx.Hwnd -X $gapClickX -Y $gapClickY
    Start-Sleep -Milliseconds 300
    $reclickLinesGap = @(Get-Content $tracePath |
                         Where-Object { $_ -match 'focus-reclick field=SizeW' })
    $v3b_ok = $false
    if ($reclickLinesGap.Count -gt 0) {
        $lastGap = $reclickLinesGap[-1]
        if ($lastGap -match 'caret=0 prev-caret=') {
            $v3b_ok = $true
            Write-Host "  V3b PASS  gap-zone click also clamps caret=0 (gap in hit-test path)"
        } else {
            if ($lastGap -match 'caret=(\d+) prev-caret=') {
                Write-Host "  V3b FAIL  gap-zone click caret=$($Matches[1]) (gap not applied to hit-test interiorL?)"
            } else {
                Write-Host "  V3b FAIL  unexpected reclick line shape: $lastGap"
            }
        }
    } else {
        Write-Host "  V3b FAIL  no focus-reclick emit after gap-zone click"
    }
    $results += $v3b_ok

    # ─── V4 (commit half): re-click value region, type "5", commit.
    Click-Field -Hwnd $ctx.Hwnd -Rect $rW
    Start-Sleep -Milliseconds 200
    Type-Text -Hwnd $ctx.Hwnd -Text "5"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Start-Sleep -Milliseconds 400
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
    Start-Sleep -Milliseconds 300
    # Re-fetch the SizeH rect after the V4 commit (the commit may
    # have re-rendered; trace appends, so latest rect is current).
    $rH2 = Get-FieldRect -TracePath $tracePath -FieldId "SizeH" -Zone "main"
    if ($null -eq $rH2) { throw "V5 setup: SizeH rect never re-emitted after V4 commit" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rH2
    Start-Sleep -Milliseconds 300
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
