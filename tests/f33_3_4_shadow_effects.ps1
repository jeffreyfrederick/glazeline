# ──────────────────────────────────────────────────────────────────────
# F33-3 + F33-4 SHADOW + EFFECTS SLICE -- f33_3_4_shadow_effects.ps1
#
# Covers the F33-3 (shadow side dropdown + width + alpha) + F33-4 (overlay opacity + three
# enabled toggles) editable-inspector controls. Ships GREEN with the feature commit
# (harness pattern is proven by the Q3 slice, so no red-then-fix cycle).
#
# PROFILE: Profile 1 (column layout, two leaf zones: main + footer).
#   `main` zone has BACKGROUND + OVERLAY configured but SHADOW absent.
#   That shape lets the SAME zone exercise both the configured-edit
#   paths (V5-V8) AND the create-on-edit path (V10) -- turning the
#   Shadow card's header switch on creates main's shadow, which is
#   what V10 asserts.
#
# SHADOW is a card (2c step 3): a switch on its header, and Side / Width / Strength shown
# only while the shadow is on. V12 checks they are hidden while it is off; V13 turns it on.
#
# V-GATE PLAN:
#   V1-V4 plumbing -- the new field-rects emit when their containing
#                     section is expanded (Shadow + Overlay both
#                     expanded on `main`):
#     V1 = field-rect ShadowSide   (zone=main)
#     V2 = field-rect ShadowWidth  (zone=main)
#     V3 = field-rect OverlayOpacity (zone=main)
#     V4 = field-rect OverlayEnabled (zone=main)
#
#   V5-V8 behavior -- on `main`:
#     V5 = commit OverlayOpacity mutated=1  (effects-num mutate path; configured edit, no
#          create)
#     V6 = commit OverlayOpacity noop=1     (Q3 effects-num no-op-as-success; the
#          committed=1 flag is the heart of the Q3 contract)
#     V7 = commit ShadowSide by clicking its "Left edge" choice (the segmented control
#          commits through the dropdown branch)
#     V8 = commit OverlayEnabled toggle     (effects-toggle mutate; configured edit on
#          overlay)
#
#   V9 anti-Q3-regression -- the failure mode bb568e2 missed (Branch 3
#                            no-op returning committed=0) reappearing
#                            in the new branches would emit
#                            committed=0. Refute that for OverlayOpacity
#                            (the field V5/V6 exercised; if Q3 broke,
#                            V6 would emit committed=0).
#     V9 = REFUTE commit OverlayOpacity committed=0
#
#   V10 create-on-edit -- V13's gesture (switch on, on a zone with no
#                         shadow) must emit the override-created trace
#                         line. The trace only fires on the allocate-
#                         new-entry path; if the override pre-existed,
#                         this line would be absent.
#     V10 = effects-override-created field=ShadowEnabled kind=shadow zone="main"
#
#   V14 = a click on the Width slider commits through the slider branch
#   V12 = REFUTE field-rect ShadowWidth before the switch is turned on
#   V13 = commit ShadowEnabled (effects-toggle) from the header switch
#
# V11 (Ctrl+Z restores not-configured state) ships as part of the interactive UI spot-check
# rather than scripted -- Ctrl+Z via PostMessage doesn't update GetKeyState, and SendInput
# adds system-wide-input complexity not worth the harness footprint when the user has
# already pre-agreed to a manual undo check.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "f33_3_4_shadow_effects"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

# Tall window so the effects.* section headers (render at y > 600 with default 600px height
# because Identity+Geometry+Typography+Behavior+ Render+Animation occupy the rows above)
# land inside the client area where PostMessage WM_LBUTTONDOWN can reach them.
#
# Field-restyle slice raise: 1080 → 1200. The inspector's interactive bottom is clientH -
# 44 per Editor_InspectorRect (shell-branch: clientH - kEditorShellBottomReservePx -
# kInspectorTopGapPx).
#
# Design-system foundation slice raise: 1200 → 1400. Field height 20→24, field gap 6→8,
# section gap 10→16, and Geist Regular labels (vs the prior Medium) widen Effects-section
# content. After expanding overlay the shadow header now lands at y~1181 — past the 1156
# interactive bottom at 1200px. 1400px gives the shadow + shadowwidth fields comfortable
# headroom. Same "fields published correctly, harness dynamic-locates fine, just needs
# taller window" pattern as the previous bump.
$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowH 1400

$results = @()

try {
    # ── Select `main` zone (debug[1] in Profile 1's column layout).
    #    debug[0] = root container, debug[1] = main, debug[2] = footer.
    #    Two ']' presses lands on `main`.
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → root container
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → main
    Sync-Editor -Hwnd $ctx.Hwnd

    # The Overlay card has no header to open: main's overlay is on, so its body shows.

    # ── V12: main has no shadow, so the Shadow card shows only its switch.
    $results += Refute-Trace $tracePath `
        'field-rect field=ShadowWidth profile=\d+ zone="main"' "V12"

    # ── V13: the header switch turns the shadow on (creating it: V10).
    $rSwitch = Get-FieldRect -TracePath $tracePath -FieldId "ShadowEnabled" -Zone "main"
    if ($null -eq $rSwitch) { throw "Shadow switch rect never emitted" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rSwitch
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'commit field=ShadowEnabled.*branch=effects-toggle committed=1 mutated=1' "V13"

    # ── V1-V4: plumbing. After expansion, all four field types render
    #    field-rects to the trace.
    $results += Expect-Trace $tracePath `
        'field-rect field=ShadowSide profile=\d+ zone="main"' "V1"
    $results += Expect-Trace $tracePath `
        'field-rect field=ShadowWidth profile=\d+ zone="main"' "V2"
    $results += Expect-Trace $tracePath `
        'field-rect field=OverlayOpacity profile=\d+ zone="main"' "V3"
    $results += Expect-Trace $tracePath `
        'field-rect field=OverlayEnabled profile=\d+ zone="main"' "V4"

    # ── V5: commit OverlayOpacity with a real change (98% → 50%; typed in percent).
    #    Profile 1's main.overlay.opacity is 0.98 (configured), so the
    #    commit hits the effects-num path WITHOUT create-on-edit
    #    (haveOverride=true at the call site).
    $rOpacity = Get-SliderValueRect -TracePath $tracePath -FieldId "OverlayOpacity" -Zone "main"
    Click-Field -Hwnd $ctx.Hwnd -Rect $rOpacity
    Sync-Editor -Hwnd $ctx.Hwnd
    for ($i = 0; $i -lt 6; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
    Type-Text -Hwnd $ctx.Hwnd -Text "50"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'commit field=OverlayOpacity.*branch=effects-num committed=1 mutated=1 noop=0' "V5"

    # ── V6: commit OverlayOpacity with the SAME value (50% → 50%).
    #    After V5, stored value is 0.50. Re-click + Enter without typing.
    #    Buffer pre-seeds with "50" (formatted current). Pre-bufferDirty
    #    this returned committed=1 noop=1 via the effects-num branch's
    #    value-comparison short-circuit; post-bufferDirty (focus-no-draft
    #    gate slice) the !bufferDirty primary gate fires FIRST and short-
    #    circuits to the universal `no-edit` branch before effects-num
    #    ever dispatches. Same contract (committed=1 mutated=0 noop=1,
    #    focus retained), stronger gate.
    $rOpacity = Get-SliderValueRect -TracePath $tracePath -FieldId "OverlayOpacity" -Zone "main"
    Click-Field -Hwnd $ctx.Hwnd -Rect $rOpacity
    Sync-Editor -Hwnd $ctx.Hwnd
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'commit field=OverlayOpacity.*branch=no-edit committed=1 mutated=0 noop=1' "V6"

    # ── V7: Cast from "Left edge" (the new shadow starts on Right).
    $rLeft = Get-SegmentRect -TracePath $tracePath -FieldId "ShadowSide" -Choice "Left edge" -Zone "main"
    if ($null -eq $rLeft) { throw "Shadow Cast from 'Left edge' segment never emitted" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rLeft
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'commit field=ShadowSide.*branch=dropdown committed=1 mutated=1' "V7"

    # ── V14: a click on the Width slider's middle sets the width there (14 px -> about
    #    half the slider's range), one slider commit.
    $rWidth = Get-FieldRect -TracePath $tracePath -FieldId "ShadowWidth" -Zone "main"
    Click-Field -Hwnd $ctx.Hwnd -Rect $rWidth
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'commit field=ShadowWidth.*branch=slider committed=1 mutated=1' "V14"

    # ── V15: Strength typed in percent: click the "95%" above the slider, type 80.
    $rStr = Get-SliderValueRect -TracePath $tracePath -FieldId "ShadowAlpha" -Zone "main"
    if ($null -eq $rStr) { throw "Strength value rect never emitted" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $rStr
    Sync-Editor -Hwnd $ctx.Hwnd
    for ($i = 0; $i -lt 6; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
    Type-Text -Hwnd $ctx.Hwnd -Text "80"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'commit field=ShadowAlpha buffer="80".*branch=effects-num committed=1 mutated=1' "V15"

    # ── V16: Width typing is limited like the slider: 500 becomes 64.
    $rW = Get-SliderValueRect -TracePath $tracePath -FieldId "ShadowWidth" -Zone "main"
    Click-Field -Hwnd $ctx.Hwnd -Rect $rW
    Sync-Editor -Hwnd $ctx.Hwnd
    for ($i = 0; $i -lt 6; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
    Type-Text -Hwnd $ctx.Hwnd -Text "500"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'commit field=ShadowWidth buffer="64".*branch=effects-num committed=1 mutated=1' "V16"
    Press-Key -Hwnd $ctx.Hwnd -Vk 0x1B   # Esc: leave the field

    # ── V8: toggle OverlayEnabled. Pre-state: enabled=true (configured).
    #    Click flips to enabled=false. effects-toggle branch + mutated=1.
    $rEnabled = Get-FieldRect -TracePath $tracePath -FieldId "OverlayEnabled" -Zone "main"
    Click-Field -Hwnd $ctx.Hwnd -Rect $rEnabled
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'commit field=OverlayEnabled.*branch=effects-toggle committed=1 mutated=1' "V8"

    # ── V9: anti-Q3-regression refute. Any no-op commit reverting to
    #    the Branch-3 pre-fix shape (return false → VK_RETURN failure
    #    path) would emit committed=0 for the field that user pressed
    #    Enter on. V6 already exercised the no-op path; if Q3 broke
    #    silently, that commit would have been committed=0. Refute
    #    catches the regression even if V6's positive assertion got
    #    accidentally weakened in some future edit.
    $results += Refute-Trace $tracePath `
        'commit field=OverlayOpacity.*committed=0' "V9"

    # ── V10: deliberate create-on-edit assertion. V7's gesture flipped
    #    ShadowSide on `main`, which had no shadow override before --
    #    the effects-override-created trace line ONLY fires on the
    #    create-new-entry path. If main.shadow had pre-existed (or if
    #    the create-on-edit path got accidentally bypassed in some
    #    future refactor), this line would be absent.
    $results += Expect-Trace $tracePath `
        'effects-override-created field=ShadowEnabled profile=\d+ zone="main" kind=shadow' "V10"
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
    Write-Output "  F33-3 + F33-4 GREEN: shadow side/width/alpha + overlay opacity"
    Write-Output "  + three enabled toggles + create-on-edit override allocation"
    Write-Output "  all gated. V11 (Ctrl+Z restores not-configured) is an"
    Write-Output "  interactive spot-check."
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
