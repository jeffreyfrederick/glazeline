# ──────────────────────────────────────────────────────────────────────
# brand_panel.ps1 -- the brand's panel and quick bar: Text, Text color, Background.
#
# PROFILE: Profile 1 (shows the brand, no logo). Real default view: -AutoFit -NoOverlay.
# colors.json is a copy (GLAZELINE_COLORS_PATH), so the shipped file is never touched; the
# profile file is restored at the end.
#
#   V1 = selecting the brand shows Replace logo, Edit text, Colors
#   V2 = the panel has the Text field, the Text color well and the Background switch
#   V3 = Edit text focuses the Text field; typing NEWSROOM and Enter commits it (one change)
#   V4 = Ctrl+S saves "text": "NEWSROOM" on the layout file's brand item (format 2)
#   V5 = Colors reveals the brand's Background card
#   V6 = the Background switch creates effects.regions.brand (an entry under "brand")
#   V7 = Text color opens the picker on the current color; Escape cancels and colors.json
#        is unchanged
#   V8 = Text color, type FFD700 in the picker's hex field, Enter: a draft change,
#        colors.json not written
#   V9 = Undo puts the old color back; Redo the new one
#   V10 = Save writes "color" on the layout file's brand item; colors.json is unchanged
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "brand_panel"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\profiles\profile-1.json"))
$colorsCopy   = Join-Path $PSScriptRoot "_runs\${scenarioName}_colors.json"
$results = @()
$VK_RETURN = 0x0D
$VK_ESCAPE = 0x1B
$WM_COMMAND = 0x0111
$CMD_SAVE   = 9
# The picker writes this once its close animation is over, after anything the close writes.
$PICKER_CLOSED   = '^\[picker\] closed which=color$'
$PICKER_CLOSE_MS = 5000   # wait limit for the close

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Count-Trace([string]$pattern) {
    return @(Get-Content $tracePath | Where-Object { $_ -match $pattern }).Count
}
function Get-QuickPill([string]$label) {
    $pat = '\[editor\] quickbar-rect label="' + [regex]::Escape($label) + '" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)'
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pat) { $m = $Matches.Clone() } }
    if ($null -eq $m) { return $null }
    return [pscustomobject]@{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
}
function Click-Rect($ctx, $r) {
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}

$profileBackup = [System.IO.File]::ReadAllBytes($profilePath)
New-Item -ItemType Directory -Force (Split-Path $colorsCopy) | Out-Null
Copy-Item (Join-Path $PSScriptRoot "..\assets\colors.json") $colorsCopy -Force
$colorsBefore = [System.IO.File]::ReadAllBytes($colorsCopy)
$env:GLAZELINE_COLORS_PATH = $colorsCopy

$ctx = Boot-Editor -ProfileName "Profile 1" -TracePath $tracePath -WindowW 1920 -WindowH 1000 -AutoFit -NoOverlay
try {
    $brand = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match 'chrome-rect which=brand stored=\d+ selected=\d x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') {
            $brand = [pscustomobject]@{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
        }
    }
    if ($null -eq $brand -or $brand.W -le 0) { throw "INFRA -- no brand on the strip" }
    Click-Rect $ctx $brand

    # V1
    $labels = @("Replace logo", "Edit text", "Colors") | Where-Object { $null -ne (Get-QuickPill $_) }
    $results += Report (@($labels).Count -eq 3) ("V1: brand pills '{0}'" -f ($labels -join ","))

    # V2
    $results += Report ($null -ne (Get-FieldRect -TracePath $tracePath -FieldId "BrandText" -Zone "brand")) "V2a: Text field"
    $results += Report ($null -ne (Get-FieldRect -TracePath $tracePath -FieldId "BrandTextColor" -Zone "brand")) "V2b: Text color well"
    $results += Report ($null -ne (Get-FieldRect -TracePath $tracePath -FieldId "BackgroundEnabled" -Zone "brand")) "V2c: Background switch"

    # V3
    Click-Rect $ctx (Get-QuickPill "Edit text")
    $results += Expect-Trace $tracePath '\[editor\] quickbar-action label="Edit text"' "V3a"
    $results += Expect-Trace $tracePath 'focus-enter field=BrandText' "V3b"
    Type-Text -Hwnd $ctx.Hwnd -Text "NEWSROOM"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath 'commit field=BrandText buffer="NEWSROOM".*branch=brand-text committed=1 mutated=1' "V3c"

    # V4
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $saved = Get-Content -Path $profilePath -Raw -Encoding UTF8
    $brandItem = @(($saved | ConvertFrom-Json).strip.items | Where-Object { $_.widget -eq "brand" })
    $results += Report (($brandItem.Count -eq 1) -and ($brandItem[0].text -eq "NEWSROOM")) "V4: layout file's brand item has text NEWSROOM"

    # V5
    Click-Rect $ctx (Get-QuickPill "Colors")
    $results += Expect-Trace $tracePath '\[inspector\] reveal key=chrome\.brand\.background' "V5"

    # V6
    $sw = Get-FieldRect -TracePath $tracePath -FieldId "BackgroundEnabled" -Zone "brand"
    if ($null -ne $sw) { Click-Rect $ctx $sw }
    $results += Expect-Trace $tracePath 'effects-override-created field=BackgroundEnabled profile=\d+ zone="brand" kind=background' "V6"

    # V7 (the Colors pill scrolled the panel down to the background card; bring the text
    # color well back into view first. Its rect can be above the panel, at a negative y,
    # which Get-FieldRect does not read.)
    function Get-WellRect {
        $m = $null
        foreach ($line in Get-Content $tracePath) {
            if ($line -match 'field-rect field=BrandTextColor profile=\d+ zone="brand" x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') { $m = $Matches.Clone() }
        }
        if ($null -eq $m) { return $null }
        return @{ X = [int]$m[1]; Y = [int]$m[2]; W = [int]$m[3]; H = [int]$m[4] }
    }
    $tc = Get-WellRect
    for ($i = 0; $i -lt 8 -and $null -ne $tc -and $tc.Y -lt 60; ++$i) {
        Scroll-Wheel -Hwnd $ctx.Hwnd -X ($tc.X + 4) -Y 300 -Notches 2
        Sync-Editor -Hwnd $ctx.Hwnd
        $tc = Get-WellRect
    }
    if ($null -ne $tc) { Click-Rect $ctx $tc }
    $results += Expect-Trace $tracePath '\[inspector\] brand-text-color open value="#FFFFFF"' "V7a"
    $mark = Get-TraceMark $tracePath
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    $null = Wait-Trace -TracePath $tracePath -Pattern $PICKER_CLOSED -Since $mark -TimeoutMs $PICKER_CLOSE_MS
    $same = [System.Linq.Enumerable]::SequenceEqual([byte[]]$colorsBefore, [byte[]][System.IO.File]::ReadAllBytes($colorsCopy))
    $results += Report $same "V7b: Escape leaves colors.json unchanged"

    # V8: type a new hex in the picker and press Enter.
    $tc = Get-FieldRect -TracePath $tracePath -FieldId "BrandTextColor" -Zone "brand"
    if ($null -ne $tc) { Click-Rect $ctx $tc }
    $hex = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match '\[picker\] hex-rect x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)') {
            $hex = [pscustomobject]@{ X = [int]$Matches[1]; Y = [int]$Matches[2]; W = [int]$Matches[3]; H = [int]$Matches[4] }
        }
    }
    if ($null -eq $hex) { throw "V8 INFRA -- no picker hex-rect" }
    Click-Rect $ctx $hex
    $VK_BACK = 0x08
    for ($i = 0; $i -lt 10; ++$i) { Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK }
    Type-Text -Hwnd $ctx.Hwnd -Text "#FFD700"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Expect-Trace $tracePath '\[inspector\] brand-text-color draft value="#FFD700"' "V8a"
    $same = [System.Linq.Enumerable]::SequenceEqual([byte[]]$colorsBefore, [byte[]][System.IO.File]::ReadAllBytes($colorsCopy))
    $results += Report $same "V8b: choosing a color does not write colors.json"

    # V9: Undo puts the old color back (the picker opens on it); Redo brings the new one.
    $CMD_UNDO = 12; $CMD_REDO = 13
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_UNDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $opens = Count-Trace '\[inspector\] brand-text-color open value="#FFFFFF"'
    Click-Rect $ctx $tc
    $results += Report ((Count-Trace '\[inspector\] brand-text-color open value="#FFFFFF"') -eq $opens + 1) "V9a: Undo restores the text color"
    $mark = Get-TraceMark $tracePath
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    $null = Wait-Trace -TracePath $tracePath -Pattern $PICKER_CLOSED -Since $mark -TimeoutMs $PICKER_CLOSE_MS
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_REDO, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    Click-Rect $ctx $tc
    $results += Expect-Trace $tracePath '\[inspector\] brand-text-color open value="#FFD700"' "V9b"
    $mark = Get-TraceMark $tracePath
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    $null = Wait-Trace -TracePath $tracePath -Pattern $PICKER_CLOSED -Since $mark -TimeoutMs $PICKER_CLOSE_MS

    # V10: Save writes it on this layout's brand item; colors.json is not written.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_SAVE, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $saved = Get-Content -Path $profilePath -Raw -Encoding UTF8
    $brandItem = @(($saved | ConvertFrom-Json).strip.items | Where-Object { $_.widget -eq "brand" })
    $results += Report (($brandItem.Count -eq 1) -and ($brandItem[0].color -eq "#FFD700")) "V10a: the layout file's brand item has color #FFD700"
    $same = [System.Linq.Enumerable]::SequenceEqual([byte[]]$colorsBefore, [byte[]][System.IO.File]::ReadAllBytes($colorsCopy))
    $results += Report $same "V10b: colors.json unchanged"
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_COLORS_PATH -ErrorAction SilentlyContinue
    [System.IO.File]::WriteAllBytes($profilePath, $profileBackup)
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
Write-Output "  See trace at: $tracePath"
exit 1
