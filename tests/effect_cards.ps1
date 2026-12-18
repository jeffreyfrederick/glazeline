# ──────────────────────────────────────────────────────────────────────
# effect_cards.ps1 -- the OVERLAY and BACKGROUND cards (2c step 6).
#
# PROFILE: Resize Test Row. rt_d has no overlay and no background.
#
#   V1 = each card shows only its header switch (no Opacity slider)
#   V2 = Overlay's switch creates an overlay that is on; the Opacity slider appears
#   V3 = a click at the Opacity slider's middle commits through the slider branch
#   V4 = Opacity typed in percent: "40" commits
#   V5 = Background's switch creates a background that is on
#   V6 = Overlay's switch again turns it off; the slider goes away
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "effect_cards"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()
$VK_RETURN = 0x0D
$VK_BACK   = 0x08

$ctx = Boot-Editor -ProfileName "Resize Test Row" -TracePath $tracePath -WindowW 1920 -WindowH 1400
try {
    Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_d" | Out-Null

    # V1
    $results += Expect-Trace $tracePath 'field-rect field=OverlayEnabled profile=\d+ zone="rt_d"' "V1a"
    $results += Expect-Trace $tracePath 'field-rect field=BackgroundEnabled profile=\d+ zone="rt_d"' "V1b"
    $results += Refute-Trace $tracePath 'field-rect field=OverlayOpacity profile=\d+ zone="rt_d"' "V1c"

    # V2
    $sw = Get-FieldRect -TracePath $tracePath -FieldId "OverlayEnabled" -Zone "rt_d"
    Click-Field -Hwnd $ctx.Hwnd -Rect $sw
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'effects-override-created field=OverlayEnabled profile=\d+ zone="rt_d" kind=overlay' "V2a"
    $results += Expect-Trace $tracePath 'commit field=OverlayEnabled.*branch=effects-toggle committed=1 mutated=1' "V2b"
    $results += Expect-Trace $tracePath 'field-rect field=OverlayOpacity profile=\d+ zone="rt_d"' "V2c"

    # V3
    $sl = Get-FieldRect -TracePath $tracePath -FieldId "OverlayOpacity" -Zone "rt_d"
    Click-Field -Hwnd $ctx.Hwnd -Rect $sl
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'commit field=OverlayOpacity.*branch=slider committed=1 mutated=1' "V3"

    # V4
    $val = Get-SliderValueRect -TracePath $tracePath -FieldId "OverlayOpacity" -Zone "rt_d"
    if ($null -eq $val) { throw "Opacity value rect never emitted" }
    Click-Field -Hwnd $ctx.Hwnd -Rect $val
    Sync-Editor -Hwnd $ctx.Hwnd
    for ($i = 0; $i -lt 4; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
    Type-Text -Hwnd $ctx.Hwnd -Text "40"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'commit field=OverlayOpacity buffer="40".*branch=effects-num committed=1 mutated=1' "V4"
    Press-Key -Hwnd $ctx.Hwnd -Vk 0x1B

    # V5
    $bg = Get-FieldRect -TracePath $tracePath -FieldId "BackgroundEnabled" -Zone "rt_d"
    Click-Field -Hwnd $ctx.Hwnd -Rect $bg
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'effects-override-created field=BackgroundEnabled profile=\d+ zone="rt_d" kind=background' "V5a"
    $results += Expect-Trace $tracePath 'commit field=BackgroundEnabled.*branch=effects-toggle committed=1 mutated=1' "V5b"

    # V6: turn Overlay off. Every frame drawn after the commit has the switch but no slider.
    $sw = Get-FieldRect -TracePath $tracePath -FieldId "OverlayEnabled" -Zone "rt_d"
    Click-Field -Hwnd $ctx.Hwnd -Rect $sw
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'commit field=OverlayEnabled.*branch=effects-toggle committed=1 mutated=1' "V6a"
    $lines = @(Get-Content $tracePath)
    $at = -1
    for ($i = $lines.Count - 1; $i -ge 0; --$i) {
        if ($lines[$i] -match 'commit field=OverlayEnabled') { $at = $i; break }
    }
    $after = if ($at -ge 0) { $lines[($at + 1)..($lines.Count - 1)] } else { @() }
    $frames = @($after | Where-Object { $_ -match 'field-rect field=OverlayEnabled profile=\d+ zone="rt_d"' }).Count
    $slider = @($after | Where-Object { $_ -match 'field-rect field=OverlayOpacity profile=\d+ zone="rt_d"' }).Count
    $ok = ($frames -gt 0) -and ($slider -eq 0)
    Write-Host ("  {0}  V6b: {1} frames after the switch, {2} with a slider" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $frames, $slider)
    $results += $ok
}
finally { Stop-Editor -Ctx $ctx }

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
Write-Output "  See trace at: $tracePath"
exit 1
