# ──────────────────────────────────────────────────────────────────────
# width_kind.ps1 -- the SIZE card's "Width: Fill / Fixed" (2c step 5).
#
# PROFILE: Resize Test Row. rt_d fills (flex 1), rt_e fills (flex 2), rt_c is fixed (200).
#
#   V1 = rt_d shows Fill chosen, and no W field (W shows only for a Fixed width)
#   V2 = Fixed: rt_d stores the width it had (size, no flex), and W appears
#   V3 = Fill again: rt_d gets back a flex, and keeps its width (within 2 px)
#   V4 = the root (the strip) shows Width as Fixed / Fill too (format 2 step 5): Fixed, its
#        width set in the file
#   V5 = Height: rt_d fills the row's height (no row_height): Fill chosen, no H; Fixed stores
#        row_height (its height now) and H appears; Fill again clears it
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "width_kind"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$results = @()

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

$ctx = Boot-Editor -ProfileName "Resize Test Row" -TracePath $tracePath -WindowW 1920 -WindowH 900
try {
    $d0 = Select-Zone -Hwnd $ctx.Hwnd -TracePath $tracePath -Zone "rt_d"

    # V1
    $fill = Get-SegmentRect -TracePath $tracePath -FieldId "WidthKind" -Choice "Fill" -Zone "rt_d"
    $results += Report (($null -ne $fill) -and ($fill.Chosen -eq 1)) "V1a: rt_d Width shows Fill chosen"
    $results += Refute-Trace $tracePath 'field-rect field=SizeW profile=\d+ zone="rt_d"' "V1b"

    # V2
    $fixed = Get-SegmentRect -TracePath $tracePath -FieldId "WidthKind" -Choice "Fixed" -Zone "rt_d"
    Click-Field -Hwnd $ctx.Hwnd -Rect $fixed
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'commit field=WidthKind.*branch=width-kind committed=1 mutated=1' "V2a"
    $d1 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $results += Report (($d1.Main -match '^size:') -and ([Math]::Abs($d1.W - $d0.W) -le 2)) `
        ("V2b: rt_d main={0} w {1} -> {2}" -f $d1.Main, $d0.W, $d1.W)
    $results += Expect-Trace $tracePath 'field-rect field=SizeW profile=\d+ zone="rt_d"' "V2c"

    # V3
    $fill = Get-SegmentRect -TracePath $tracePath -FieldId "WidthKind" -Choice "Fill" -Zone "rt_d"
    Click-Field -Hwnd $ctx.Hwnd -Rect $fill
    Sync-Editor -Hwnd $ctx.Hwnd
    $d2 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $results += Report (($d2.Main -match '^flex:') -and ([Math]::Abs($d2.W - $d0.W) -le 2)) `
        ("V3: rt_d main={0} w {1} -> {2}" -f $d2.Main, $d0.W, $d2.W)

    # V5: Height.
    $hf = Get-SegmentRect -TracePath $tracePath -FieldId "HeightKind" -Choice "Fill" -Zone "rt_d"
    $results += Report (($null -ne $hf) -and ($hf.Chosen -eq 1)) "V5a: rt_d Height shows Fill chosen"
    $results += Refute-Trace $tracePath 'field-rect field=SizeH profile=\d+ zone="rt_d"' "V5b"
    $hx = Get-SegmentRect -TracePath $tracePath -FieldId "HeightKind" -Choice "Fixed" -Zone "rt_d"
    Click-Field -Hwnd $ctx.Hwnd -Rect $hx
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'commit field=HeightKind.*branch=height-kind committed=1 mutated=1' "V5c"
    $d3 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $results += Report (($d3.CH -ne "-") -and ([Math]::Abs($d3.H - $d0.H) -le 2)) `
        ("V5d: rt_d ch={0} h {1} -> {2}" -f $d3.CH, $d0.H, $d3.H)
    $results += Expect-Trace $tracePath 'field-rect field=SizeH profile=\d+ zone="rt_d"' "V5e"
    $hf = Get-SegmentRect -TracePath $tracePath -FieldId "HeightKind" -Choice "Fill" -Zone "rt_d"
    Click-Field -Hwnd $ctx.Hwnd -Rect $hf
    Sync-Editor -Hwnd $ctx.Hwnd
    $d4 = Get-ZoneRect -TracePath $tracePath -Zone "rt_d"
    $results += Report ($d4.CH -eq "-") ("V5f: rt_d ch={0} after Fill" -f $d4.CH)

    # V4: the strip, selected by its left-list row.
    $row = Select-String -Path $tracePath -Pattern 'left-row group=strip name="[^"]*" selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)' |
           Select-Object -Last 1
    if (-not $row) { throw "INFRA -- no Strip row in the left list" }
    $g = $row.Matches[0].Groups
    Click-At -Hwnd $ctx.Hwnd -X ([int]$g[1].Value + 20) -Y ([int]$g[2].Value + [int]([int]$g[4].Value / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'size-card which=strip key="" w=fixed' "V4a"
    $results += Expect-Trace $tracePath 'segment-rect field=WidthKind choice="Fixed" chosen=1 zone=""' "V4b"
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
