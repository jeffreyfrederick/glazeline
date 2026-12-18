# ──────────────────────────────────────────────────────────────────────
# content_reload.ps1 -- Content mode and changes made to content.gzl by another program,
# and File > Discard changes.
#
# PROFILE: Profile 3 (zones main and alerts). Content mode opens on alerts (first zone with
# content; one slide with one item, PARITY). Real default view: -AutoFit -NoOverlay. The
# test's own copy of the data is used (tests\fixtures\data); content.gzl and content.gzl.bak
# are restored at the end.
#
#   V1 = Content mode opens on alerts, showing PARITY
#   V2 = no unsaved edits: another program's write shows at once (new text, two items), undo
#        cleared, still on alerts
#   V3 = typing marks the content changed and holds reloads
#   V4 = with unsaved edits, another program's write does not change Content mode
#   V5 = File menu with unsaved edits: Discard changes is live
#   V6 = Discard changes asks first; Escape (Cancel) keeps the edits
#   V7 = Discard: edits gone, still in Content mode on alerts, nothing written
#   V8 = after discarding, the held-back change shows (reloads live again)
#   V9 = File menu with nothing unsaved: Discard changes is dimmed
#   V10 = our own save after that is not treated as another program's change: no warning,
#         undo kept, the view stays on the saved text
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "content_reload"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$contentPath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\content.gzl"))
$bakPath      = "$contentPath.bak"
$results = @()
$VK_RETURN = 0x0D
$VK_ESCAPE = 0x1B
$VK_TAB    = 0x09
$VK_DOWN   = 0x28
$VK_CONTROL = 0x11
$VK_S      = 0x53

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}
function Count-Trace([string]$pattern) {
    return @(Get-Content $tracePath | Where-Object { $_ -match $pattern }).Count
}
function Last-Trace([string]$pattern) {
    $m = $null
    foreach ($line in Get-Content $tracePath) { if ($line -match $pattern) { $m = $Matches.Clone() } }
    return $m
}
# Wait until a trace line matching the pattern appears more than $before times (its own
# counter; the shared Wait-Trace in _helpers.ps1 takes a mark instead).
function Wait-TraceCount([string]$pattern, [int]$before, [int]$timeoutMs = 4000) {
    $waited = 0
    while ($waited -lt $timeoutMs) {
        if ((Count-Trace $pattern) -gt $before) { return $true }
        Start-Sleep -Milliseconds 20   # poll interval
        $waited += 20
    }
    return $false
}
function Get-Mode([string]$label) {
    $m = Last-Trace ('\[editor\] mode-rect label="' + $label + '" chosen=(\d) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)')
    if ($null -eq $m) { return $null }
    return [pscustomobject]@{ Chosen = [int]$m[1]; X = [int]$m[2]; Y = [int]$m[3]; W = [int]$m[4]; H = [int]$m[5] }
}
function Click-Mode($ctx, [string]$label) {
    $r = Get-Mode $label
    if ($null -eq $r) { throw "INFRA -- no mode-rect for $label" }
    Click-At -Hwnd $ctx.Hwnd -X ($r.X + [int]($r.W / 2)) -Y ($r.Y + [int]($r.H / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
}
function Click-Bar($ctx, [string]$label) {
    $m = Last-Trace ('\[editor\] bar-rect label="' + $label + '" live=1 x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)')
    if ($null -eq $m) { return $false }
    Click-At -Hwnd $ctx.Hwnd -X ([int]$m[1] + [int]([int]$m[3] / 2)) -Y ([int]$m[2] + [int]([int]$m[4] / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    return $true
}
function Get-PanelPoint([string]$name) {
    $m = Last-Trace ('\[content\] hosted .*\b' + $name + '=(-?\d+),(-?\d+)')
    if ($null -eq $m) { return $null }
    return [pscustomobject]@{ X = [int]$m[1]; Y = [int]$m[2] }
}
function Label0 {
    $m = Last-Trace '\[content\] hosted .* label0="([^"]*)"'
    if ($null -eq $m) { return "" }
    return $m[1]
}
function Chip-Count {
    $m = Last-Trace '\[content\] hosted (.*)'
    if ($null -eq $m) { return -1 }
    return ([regex]::Matches($m[1], '\bchip\d+=')).Count
}
function Current-Zone {
    $m = Last-Trace '\[editor\] mode=(\w+) zone="([^"]*)"'
    if ($null -eq $m) { return "" }
    return "$($m[1]):$($m[2])"
}
# Select the first item and type into its text.
function Type-IntoItem($ctx, [string]$text) {
    $chip = Get-PanelPoint "chip0"
    if ($null -eq $chip) { throw "INFRA -- no chip0 in the panel layout" }
    Click-At -Hwnd $ctx.Hwnd -X $chip.X -Y $chip.Y
    Sync-Editor -Hwnd $ctx.Hwnd
    $tf = Get-PanelPoint "text"
    if ($null -eq $tf) { throw "INFRA -- no text field after selecting chip0" }
    Click-At -Hwnd $ctx.Hwnd -X $tf.X -Y $tf.Y
    Type-Text -Hwnd $ctx.Hwnd -Text $text
    Sync-Editor -Hwnd $ctx.Hwnd
}
# Another program rewrites content.gzl: the alerts slide's item becomes $items.
$original = [System.IO.File]::ReadAllText($contentPath)
$nl = if ($original.Contains("`r`n")) { "`r`n" } else { "`n" }
$alertsItem = '<text color="#3B82F6">PARITY</text>'
function Write-Outside([string[]]$items) {
    $with = ($items | ForEach-Object { "<text>$_</text>" }) -join "$nl      "
    $text = $original.Replace($alertsItem, $with)
    if ($text -eq $original) { throw "INFRA -- the alerts item was not found in content.gzl" }
    [System.IO.File]::WriteAllText($contentPath, $text, (New-Object System.Text.UTF8Encoding($false)))
}
# Open File in the top bar and choose Discard changes (third live item when there are edits).
function Choose-Discard($ctx) {
    if (-not (Click-Bar $ctx "File")) { throw "INFRA -- no File title on the top bar" }
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DOWN
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DOWN
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DOWN
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
}

$contentBackup = [System.IO.File]::ReadAllBytes($contentPath)
$bakBackup = if (Test-Path $bakPath) { [System.IO.File]::ReadAllBytes($bakPath) } else { $null }
$ctx = Boot-Editor -ProfileName "Profile 3" -TracePath $tracePath -WindowW 1600 -WindowH 1000 -AutoFit -NoOverlay
try {

    # V1: nothing selected, then Content (alerts)
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Click-Mode $ctx "Content"
    $results += Report ((Current-Zone) -eq "Content:alerts" -and (Label0).Contains("PARITY") -and (Chip-Count) -eq 1) `
                       ("V1: Content on alerts, '{0}', {1} item(s)" -f (Label0), (Chip-Count))

    # V2: another program's write, no unsaved edits
    $reloads = Count-Trace '\[content\] reloaded own=0 '
    Write-Outside @("OUTSIDE ONE", "SECOND")
    $seen = Wait-TraceCount '\[content\] reloaded own=0 ' $reloads
    Sync-Editor -Hwnd $ctx.Hwnd
    $r = Last-Trace '\[content\] reloaded own=0 slides=(\d+) items=(\d+) sel=(-?\d+) undo=(\d+) first="([^"]*)"'
    $results += Report ($seen -and $null -ne $r -and $r[2] -eq "2" -and $r[5] -eq "OUTSIDE ONE" -and $r[4] -eq "0") `
                       ("V2a: reloaded at once ({0})" -f $(if ($r) { $r[0] } else { "none" }))
    $results += Report ((Label0).Contains("OUTSIDE ONE") -and (Chip-Count) -eq 2 -and (Current-Zone) -eq "Content:alerts") `
                       ("V2b: slide card '{0}', {1} items, {2}" -f (Label0), (Chip-Count), (Current-Zone))

    # V3: an unsaved edit holds reloads
    $held = Count-Trace '\[content\] reloads=held'
    Type-IntoItem $ctx "XY"
    $dirty = (Count-Trace '\[content\] \S+ sel=\d+ caret=\d+ dirty=1 .*text="OUTSIDE ONEXY"') -gt 0
    $results += Report ($dirty -and (Wait-TraceCount '\[content\] reloads=held' $held 2000)) "V3: typing marks the content changed and holds reloads"

    # V4: another program's write while edits are unsaved
    $reloads = Count-Trace '\[content\] reloaded '
    Write-Outside @("OUTSIDE TWO")
    Start-Sleep -Milliseconds 1500   # time: several 400 ms content polls pass while the reload is held (nothing is written)
    $results += Report ((Count-Trace '\[content\] reloaded ') -eq $reloads -and -not (Label0).Contains("OUTSIDE TWO") -and
                        (Label0).Contains("XY") -and (Chip-Count) -eq 2) ("V4: Content mode unchanged ('{0}')" -f (Label0))

    # V5 + V6: File > Discard changes, then Escape on the prompt
    $menus = Count-Trace '\[content\] file-menu discard=1'
    $discards = Count-Trace '\[content\] discarded '
    Choose-Discard $ctx
    $results += Report ((Count-Trace '\[content\] file-menu discard=1') -eq $menus + 1) "V5: Discard changes is live with unsaved edits"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Report ((Count-Trace '\[content\] discarded ') -eq $discards -and (Label0).Contains("XY") -and
                        (Count-Trace '\[content\] reloaded ') -eq $reloads) "V6: Cancel keeps the edits"

    # V7: Discard for real (Tab moves from Cancel to Discard)
    $designs = Count-Trace '\[editor\] mode=Design'
    Choose-Discard $ctx
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_TAB
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $disk = [System.IO.File]::ReadAllText($contentPath)
    $results += Report ((Count-Trace '\[content\] discarded sel=-1 caret=\d+ dirty=0 undo=0 redo=0') -eq $discards + 1 -and
                        (Count-Trace '\[editor\] mode=Design') -eq $designs -and (Current-Zone) -eq "Content:alerts" -and
                        $disk.Contains("OUTSIDE TWO") -and -not $disk.Contains("XY")) "V7: discarded, still in Content on alerts, nothing written"

    # V8: the held-back change shows now
    $seen = Wait-TraceCount '\[content\] reloaded own=\d .*first="OUTSIDE TWO"' 0
    Sync-Editor -Hwnd $ctx.Hwnd
    $results += Report ($seen -and (Count-Trace '\[content\] reloads=live') -gt 0 -and (Label0).Contains("OUTSIDE TWO") -and
                        -not (Label0).Contains("XY") -and (Chip-Count) -eq 1) ("V8: held-back change shown ('{0}')" -f (Label0))

    # V9: File menu with nothing unsaved
    $menus = Count-Trace '\[content\] file-menu discard=0'
    $clicked = Click-Bar $ctx "File"
    $results += Report ($clicked -and (Count-Trace '\[content\] file-menu discard=0') -eq $menus + 1) "V9: Discard changes dimmed with nothing unsaved"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE
    Sync-Editor -Hwnd $ctx.Hwnd

    # V10: our own save is not another program's change
    Type-IntoItem $ctx "QZ"
    $saves = Count-Trace '\[content\] saved '
    $outside = Count-Trace '\[content\] reloaded own=0 '
    Click-Bar $ctx "Not saved" | Out-Null
    $saved = Wait-TraceCount '\[content\] saved ' $saves 3000
    Start-Sleep -Milliseconds 1500   # time: the reader polls after our write; no reload line must say own=0
    $own = Last-Trace '\[content\] reloaded own=1 .* undo=(\d+) first="([^"]*)"'
    $ownOk = ($null -eq $own) -or ([int]$own[1] -gt 0 -and $own[2] -eq "OUTSIDE TWOQZ")
    $results += Report ($saved -and (Count-Trace '\[content\] reloaded own=0 ') -eq $outside -and $ownOk -and
                        (Label0).Contains("OUTSIDE TWOQZ") -and [System.IO.File]::ReadAllText($contentPath).Contains("OUTSIDE TWOQZ")) `
                       ("V10: own save kept the session ({0})" -f $(if ($own) { $own[0] } else { "no reload line" }))
}
finally {
    Stop-Editor -Ctx $ctx
    [System.IO.File]::WriteAllBytes($contentPath, $contentBackup)
    # The editor keeps content.gzl.bak read-only; lift that to restore it, then put it back.
    if ($null -ne $bakBackup) {
        if (Test-Path $bakPath) { (Get-Item -Force $bakPath).IsReadOnly = $false }
        [System.IO.File]::WriteAllBytes($bakPath, $bakBackup)
        (Get-Item -Force $bakPath).IsReadOnly = $true
    }
    elseif (Test-Path $bakPath) { Remove-Item $bakPath -Force }
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($results.Count -eq 0) { Write-Output "  ERROR: no V-gates ran"; exit 2 }
if ($failures -eq 0) {
    Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"
    exit 0
} else {
    Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"
    Write-Output "  See trace at: $tracePath"
    exit 1
}
