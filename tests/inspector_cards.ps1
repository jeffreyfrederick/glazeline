# ──────────────────────────────────────────────────────────────────────
# inspector_cards.ps1 -- the Motion, Edges and Sync cards (2c step 3).
#
# PROFILE: Profile 1. `main` scrolls, extends its background and overlay past its left and
# right edges, has no fades and no sync group. `footer` is still (layout_mode static).
#
#   V1 = MOTION is closed by default; opening it shows Speed (main scrolls)
#   V2 = Align "Center" commits through the dropdown branch
#   V3 = EDGES shows "Extend past it" chosen
#   V4 = Fade Left / Right show (both sides extend); Fade width is hidden (no fade on)
#   V5 = turning Fade Left on shows Fade width
#   V6 = "Inside the zone" commits, and is then the chosen one
#   V7 = SYNC shows the Sync with menu
#   V8 = the still footer shows no Speed
#   V9 = TYPE (2c step 4) is closed by default; open shows Font / Weight / Style / Size,
#        and a typed Size commits
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "inspector_cards"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowH 1400

$results = @()

try {
    # debug[0] = root container, debug[1] = main, debug[2] = footer.
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → root container
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → main
    Sync-Editor -Hwnd $ctx.Hwnd

    # ── V1: MOTION closed, then open with Speed.
    $results += Expect-Trace $tracePath 'header-rect key=behavior collapsed=1' "V1a"
    Click-Field -Hwnd $ctx.Hwnd -Rect (Get-HeaderRect -TracePath $tracePath -Key "behavior")
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'field-rect field=ScrollSpeed profile=\d+ zone="main"' "V1b"

    # ── V2: Align Center.
    $r = Get-SegmentRect -TracePath $tracePath -FieldId "AlignmentDropdown" -Choice "Center" -Zone "main"
    if ($null -eq $r) { throw "Align 'Center' segment never emitted" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $r
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'commit field=AlignmentDropdown.*branch=dropdown committed=1 mutated=1' "V2"

    # ── V3: open EDGES; main extends.
    Click-Field -Hwnd $ctx.Hwnd -Rect (Get-HeaderRect -TracePath $tracePath -Key "render")
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'segment-rect field=RenderModeDropdown choice="Extend past it" chosen=1 zone="main"' "V3"

    # ── V4: fades offered for both extending sides; no width without a fade.
    $results += Expect-Trace $tracePath 'field-rect field=FadeEdgesLeft profile=\d+ zone="main"' "V4a"
    $results += Expect-Trace $tracePath 'field-rect field=FadeEdgesRight profile=\d+ zone="main"' "V4b"
    $results += Refute-Trace $tracePath 'field-rect field=FadeWidth profile=\d+ zone="main"' "V4c"

    # ── V5: Fade Left on → Fade width.
    Click-Field -Hwnd $ctx.Hwnd -Rect (Get-FieldRect -TracePath $tracePath -FieldId "FadeEdgesLeft" -Zone "main")
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'field-rect field=FadeWidth profile=\d+ zone="main"' "V5"

    # ── V6: Inside the zone.
    $r = Get-SegmentRect -TracePath $tracePath -FieldId "RenderModeDropdown" -Choice "Inside the zone" -Zone "main"
    Click-Field -Hwnd $ctx.Hwnd -Rect $r
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath `
        'commit field=RenderModeDropdown.*branch=dropdown committed=1 mutated=1' "V6a"
    $r = Get-SegmentRect -TracePath $tracePath -FieldId "RenderModeDropdown" -Choice "Inside the zone" -Zone "main"
    $ok = $r.Chosen -eq 1
    Write-Output ("  V6b {0}  'Inside the zone' is chosen after the click" -f $(if ($ok) { "PASS" } else { "FAIL" }))
    $results += $ok

    # ── V7: SYNC.
    Click-Field -Hwnd $ctx.Hwnd -Rect (Get-HeaderRect -TracePath $tracePath -Key "animation")
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'field-rect field=SyncGroup profile=\d+ zone="main"' "V7"

    # ── V9: TYPE.
    $results += Expect-Trace $tracePath 'header-rect key=typography collapsed=1' "V9a"
    Click-Field -Hwnd $ctx.Hwnd -Rect (Get-HeaderRect -TracePath $tracePath -Key "typography")
    Sync-Editor -Hwnd $ctx.Hwnd
    foreach ($f in @("FontFamily", "FontWeight", "FontItalic", "FontSize")) {
        $results += Expect-Trace $tracePath "field-rect field=$f profile=\d+ zone=`"main`"" "V9b-$f"
    }
    Click-Field -Hwnd $ctx.Hwnd -Rect (Get-FieldRect -TracePath $tracePath -FieldId "FontSize" -Zone "main")
    Sync-Editor -Hwnd $ctx.Hwnd
    for ($i = 0; $i -lt 6; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk 0x08 }
    Type-Text -Hwnd $ctx.Hwnd -Text "30"
    Press-Key -Hwnd $ctx.Hwnd -Vk 0x0D
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'commit field=FontSize buffer="30".*committed=1 mutated=1' "V9c"

    # ── V8: the footer is still: no Speed (MOTION stays open).
    Press-Key -Hwnd $ctx.Hwnd -Vk 0xDD       # ']' → footer
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Refute-Trace $tracePath 'field-rect field=ScrollSpeed profile=\d+ zone="footer"' "V8"
}
finally {
    Stop-Editor -Ctx $ctx
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) {
    Write-Output "  ERROR: no V-gates ran (Boot-Editor likely failed)"
    exit 2
}
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
