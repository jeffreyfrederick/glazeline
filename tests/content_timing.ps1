# ──────────────────────────────────────────────────────────────────────
# content_timing.ps1 -- Content mode's Timing card: "Time on each slide" and "Time to change"
# are typed, saved to the layout's animation_overrides for the zone's role, and read back
# after a restart.
#
# PROFILE: Content Timing (tests\fixtures\data\profiles\content-timing.json): zones alerts,
# main and side; alerts and side share the role customer_view_alerts, which the layout sets
# to hold 7 s, transition 0.6 s. Content mode opens on alerts (first zone with content). Real
# default view: -AutoFit -NoOverlay. The layout file is restored at the end.
#
#   V1  = Content opens on alerts
#   V2  = the card shows the role's values (7 s, 0.6 s) and "Also applies to: Side"
#   V3  = clicking Time on each slide focuses it with its value
#   V4  = typing 9 and Enter sets it: one undo step, the layout is unsaved
#   V5  = the top bar's Not saved pill saves the layout: the file has hold 9, transition 0.6
#   V6  = after a restart, Content mode shows 9 s from the file
#   V7  = clearing both fields shows the shared values (20 s, 0.45 s) as placeholders
#   V8  = saving then removes the role's entry from the file
#   V9  = Undo brings back the cleared values (transition, then hold), unsaved again
#   V10 = choosing another zone (main) with that unsaved Timing asks once; Don't save puts the
#         saved Timing back (no entry, Saved); main, with a role of its own, says "Only this zone"
#   V11 = File > Discard changes is live after a Timing change alone, asks, and puts the
#         value back: layout restored, still in Content on alerts, Saved, file unchanged
#   V11b = typing a value, then clicking the first item, writes the value and selects the item
#   V12 = a Timing change, then Design: one prompt; Don't save puts the value back in the
#         file and in memory (seen again in Content mode), Saved
#   V13 = a Timing change and a content edit, then Design: one prompt for both; Save writes
#         the layout (hold 5) and content.gzl, Saved
#   V14 = a Timing change, then closing the window: one prompt; Don't save closes the app with
#         no second prompt, and the file keeps hold 5
#
# content.gzl and content.gzl.bak are restored at the end too.
#
# Runs with GLAZELINE_POISON_STALE=1: what a layout run replaces is marked, so a zone or
# slide held across the run shows "#stale#" or no items instead of old values (V11, V11b).
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")
$env:GLAZELINE_POISON_STALE = "1"

$scenarioName = "content_timing"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"
$profilePath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\profiles\content-timing.json"))
$contentPath  = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "fixtures\data\content.gzl"))
$bakPath      = "$contentPath.bak"
$role         = "customer_view_alerts"
$results = @()
$VK_RETURN = 0x0D
$VK_ESCAPE = 0x1B
$VK_TAB    = 0x09
$VK_BACK   = 0x08
$VK_DOWN   = 0x28
$WM_CLOSE  = 0x0010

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
function Trace-LineCount {
    return @(Get-Content $tracePath).Count
}
# The first line matching $pattern written after line $from (a Trace-LineCount taken before
# the action), waiting up to $timeoutMs for it; $null if none came.
function Wait-LineAfter([string]$pattern, [int]$from, [int]$timeoutMs = 3000) {
    $waited = 0
    while ($true) {
        $lines = @(Get-Content $tracePath)
        for ($i = $from; $i -lt $lines.Count; $i++) {
            if ($lines[$i] -match $pattern) { return $Matches.Clone() }
        }
        if ($waited -ge $timeoutMs) { return $null }
        Start-Sleep -Milliseconds 50   # poll interval
        $waited += 50
    }
}
function Click-Bar($ctx, [string]$label) {
    $m = Last-Trace ('\[editor\] bar-rect label="' + $label + '" live=1 x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+)')
    if ($null -eq $m) { return $false }
    Click-At -Hwnd $ctx.Hwnd -X ([int]$m[1] + [int]([int]$m[3] / 2)) -Y ([int]$m[2] + [int]([int]$m[4] / 2))
    Sync-Editor -Hwnd $ctx.Hwnd
    return $true
}
# The top bar's saved state as last drawn ("Saved", "Not saved", ...).
function Saved-State {
    $m = Last-Trace '\[editor\] bar-rect label="(Saved|Not saved[^"]*)" live='
    if ($null -eq $m) { return "" }
    return $m[1]
}
function Current-Zone {
    $m = Last-Trace '\[editor\] mode=(\w+) zone="([^"]*)"'
    if ($null -eq $m) { return "" }
    return "$($m[1]):$($m[2])"
}
# The newest Timing card line: @{Role; Hold; Transition; HoldSet; TransSet; Also; Editing; Text}.
function Timing {
    $m = Last-Trace '\[content\] timing role=(\S*) hold=(\S+) transition=(\S+) holdSet=(\d) transSet=(\d) also="([^"]*)" editing=(\w+) text="([^"]*)"'
    if ($null -eq $m) { return $null }
    return [pscustomobject]@{ Role = $m[1]; Hold = $m[2]; Transition = $m[3]; HoldSet = $m[4]; TransSet = $m[5]
                              Also = $m[6]; Editing = $m[7]; Text = $m[8] }
}
function Show-Timing($t) {
    if ($null -eq $t) { return "no timing line" }
    return "hold=$($t.Hold) set=$($t.HoldSet) transition=$($t.Transition) set=$($t.TransSet) also='$($t.Also)' editing=$($t.Editing) text='$($t.Text)'"
}
function Click-Hosted($ctx, [string]$name) {
    $p = Get-HostedPoint -TracePath $tracePath -Name $name
    if ($null -eq $p) { throw "INFRA -- no '$name' in Content mode's layout" }
    Click-At -Hwnd $ctx.Hwnd -X $p.X -Y $p.Y
    Sync-Editor -Hwnd $ctx.Hwnd
}
# The role's entry in the layout file on disk, or $null when it has none.
function Disk-Entry {
    $j = [System.IO.File]::ReadAllText($profilePath) | ConvertFrom-Json
    if ($null -eq $j.animation_overrides) { return $null }
    $p = $j.animation_overrides.PSObject.Properties[$role]
    if ($null -eq $p) { return $null }
    return $p.Value
}
function Enter-Content($ctx) {
    Sync-Editor -Hwnd $ctx.Hwnd
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_ESCAPE   # nothing selected: Content opens the first zone with content
    Sync-Editor -Hwnd $ctx.Hwnd
    Click-EditorMode -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Content"
}
# Type a value into Time on each slide and press Enter. Returns the timing-set line that Enter
# wrote ([1] role, [2] hold, [3] layoutDirty), or $null if none came.
function Set-Hold($ctx, [string]$value) {
    $from = Trace-LineCount
    Click-Hosted $ctx "hold"
    Type-Text -Hwnd $ctx.Hwnd -Text $value
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    $set = Wait-LineAfter '\[content\] timing-set role=(\S*) hold=(\S+) transition=\S+ layoutDirty=(\d)' $from
    Sync-Editor -Hwnd $ctx.Hwnd   # the card and top bar redraw
    return $set
}
# Open File in the top bar and choose Discard changes (third live item when there are changes).
function Choose-Discard($ctx) {
    if (-not (Click-Bar $ctx "File")) { throw "INFRA -- no File title on the top bar" }
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DOWN
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DOWN
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_DOWN
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd   # the menu closes, then the prompt opens
}

$profileBackup = [System.IO.File]::ReadAllBytes($profilePath)
$contentBackup = [System.IO.File]::ReadAllBytes($contentPath)
$bakBackup     = if (Test-Path $bakPath) { [System.IO.File]::ReadAllBytes($bakPath) } else { $null }
$ctx = $null
try {
    $ctx = Boot-Editor -ProfileName "Content Timing" -TracePath $tracePath -WindowW 1600 -WindowH 1000 -AutoFit -NoOverlay

    # V1: Content on alerts
    Enter-Content $ctx
    $results += Report ((Current-Zone) -eq "Content:alerts") ("V1: Content opens on alerts ({0})" -f (Current-Zone))

    # V2: the role's values and the zones that share it
    $t = Timing
    $results += Report ($null -ne $t -and $t.Role -eq $role -and $t.Hold -eq "7" -and $t.Transition -eq "0.6" -and
                        $t.HoldSet -eq "1" -and $t.TransSet -eq "1" -and $t.Also -eq "Side") ("V2: card shows the role's values ({0})" -f (Show-Timing $t))

    # V3: focus Time on each slide
    Click-Hosted $ctx "hold"
    $t = Timing
    $results += Report ($null -ne $t -and $t.Editing -eq "hold" -and $t.Text -eq "7") ("V3: field focused ({0})" -f (Show-Timing $t))

    # V4: type 9 (replaces the selected 7), Enter
    $sets = Count-Trace '\[content\] timing-set '
    Type-Text -Hwnd $ctx.Hwnd -Text "9"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $set = Last-Trace ('\[content\] timing-set role=' + $role + ' hold=(\S+) transition=(\S+) layoutDirty=(\d) undo=(\d+)')
    $t = Timing
    $results += Report ((Count-Trace '\[content\] timing-set ') -eq $sets + 1 -and $null -ne $set -and $set[1] -eq "9" -and
                        $set[3] -eq "1" -and $set[4] -eq "1" -and $t.Hold -eq "9" -and $t.HoldSet -eq "1" -and $t.Editing -eq "none") `
                       ("V4: set to 9 s, one undo step, layout unsaved ({0})" -f $(if ($set) { $set[0] } else { "no timing-set line" }))

    # V5: save with the top bar's pill (Save all), then read the file
    $clicked = Click-Bar $ctx "Not saved"
    $e = Disk-Entry
    $results += Report ($clicked -and (Saved-State) -eq "Saved" -and $null -ne $e -and [double]$e.hold -eq 9 -and
                        [double]$e.transition -eq 0.6) `
                       ("V5: saved; file has hold={0} transition={1}" -f $(if ($e) { $e.hold } else { "-" }), $(if ($e) { $e.transition } else { "-" }))

    # V6: restart, Content mode reads 9 s back from the file
    Stop-Editor -Ctx $ctx
    $ctx = Boot-Editor -ProfileName "Content Timing" -TracePath $tracePath -WindowW 1600 -WindowH 1000 -AutoFit -NoOverlay
    Enter-Content $ctx
    $t = Timing
    $results += Report ((Current-Zone) -eq "Content:alerts" -and $null -ne $t -and $t.Hold -eq "9" -and $t.HoldSet -eq "1" -and
                        $t.Transition -eq "0.6") ("V6: after a restart ({0})" -f (Show-Timing $t))

    # V7: clear both fields (Backspace on the selected value; Tab goes to the other field)
    Click-Hosted $ctx "hold"
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK
    Sync-Editor -Hwnd $ctx.Hwnd
    $typing = Timing
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_TAB
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_BACK
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $t = Timing
    $results += Report ($null -ne $typing -and $typing.Editing -eq "hold" -and $typing.Text -eq "" -and
                        $null -ne $t -and $t.Hold -eq "20" -and $t.HoldSet -eq "0" -and $t.Transition -eq "0.45" -and
                        $t.TransSet -eq "0" -and $t.Editing -eq "none") ("V7: cleared, shared values shown ({0})" -f (Show-Timing $t))

    # V8: save; the role's entry is gone from the file
    $clicked = Click-Bar $ctx "Not saved"
    $raw = [System.IO.File]::ReadAllText($profilePath)
    $savedRaw = $raw
    $results += Report ($clicked -and (Saved-State) -eq "Saved" -and $null -eq (Disk-Entry) -and $raw.Contains('"animation_overrides"')) "V8: saved; no entry for the role in animation_overrides"

    # V9: Undo restores the transition, then the hold
    $undos = Count-Trace '\[content\] undo '
    Post-TestCommand-Undo -Hwnd $ctx.Hwnd
    $t1 = Timing
    Post-TestCommand-Undo -Hwnd $ctx.Hwnd
    $t2 = Timing
    $results += Report ((Count-Trace '\[content\] undo ') -eq $undos + 2 -and
                        $null -ne $t1 -and $t1.Transition -eq "0.6" -and $t1.TransSet -eq "1" -and $t1.HoldSet -eq "0" -and
                        $null -ne $t2 -and $t2.Hold -eq "9" -and $t2.HoldSet -eq "1" -and
                        (Saved-State) -eq "Not saved") `
                       ("V9: undo restored ({0} / {1})" -f (Show-Timing $t1), (Show-Timing $t2))

    # V10: choosing main with the undone (unsaved) Timing asks once; Don't save (Tab, Enter)
    # puts the saved Timing back. main has a role no other zone uses.
    $prompts   = Count-Trace '\[content\] leave-prompt content=0 timing=1'
    $rollbacks = Count-Trace '\[content\] rolled-back .* layoutRestored=1'
    Click-Hosted $ctx "zone:main"
    $asked = (Count-Trace '\[content\] leave-prompt content=0 timing=1') -eq $prompts + 1
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_TAB
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $t = Timing
    $results += Report ($asked -and (Count-Trace '\[content\] rolled-back .* layoutRestored=1') -eq $rollbacks + 1 -and
                        (Current-Zone) -eq "Content:main" -and $null -ne $t -and $t.Role -eq "customer_view" -and $t.Also -eq "" -and
                        (Saved-State) -eq "Saved" -and [System.IO.File]::ReadAllText($profilePath) -eq $savedRaw) `
                       ("V10: one prompt, Don't save, main says Only this zone (asked={0}; {1})" -f $asked, (Show-Timing $t))

    # V11: back on alerts (nothing to ask), a Timing change alone, File > Discard changes
    Click-Hosted $ctx "zone:alerts"
    $set = Set-Hold $ctx "5"
    $menus    = Count-Trace '\[content\] file-menu discard=1'
    $discards = Count-Trace '\[content\] discarded .* layoutRestored=1'
    Choose-Discard $ctx
    $live = (Count-Trace '\[content\] file-menu discard=1') -eq $menus + 1
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_TAB      # from Cancel to Discard
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $t = Timing
    $zone     = Current-Zone
    # The set names the zone's role. It once named none: the role was read through a reference
    # into the zones after the layout run had rebuilt them.
    $setOk    = $null -ne $set -and $set[1] -eq $role -and $set[2] -eq "5" -and $set[3] -eq "1" -and
                (Count-Trace '\[content\] timing-set role= ') -eq 0
    $discOk   = (Count-Trace '\[content\] discarded sel=-1 caret=\d+ dirty=0 undo=0 redo=0 .* layoutRestored=1') -eq $discards + 1
    $state    = Saved-State
    $fileSame = [System.IO.File]::ReadAllText($profilePath) -eq $savedRaw
    $results += Report ($zone -eq "Content:alerts" -and $setOk -and $live -and $discOk -and
                        $null -ne $t -and $t.Hold -eq "20" -and $t.HoldSet -eq "0" -and $state -eq "Saved" -and $fileSame) `
                       ("V11: Discard put Timing back (zone={0} set={1} menu live={2} discarded={3} file same={4}; {5}; {6})" -f
                        $zone, $(if ($set) { $set[0] } else { "none" }), $live, $discOk, $fileSame, (Show-Timing $t), $state)

    # V11b: type a value, then click the first item instead of pressing Enter. The click
    # writes the value (a layout run), then selects the item from the slide it found first.
    $from = Trace-LineCount
    Click-Hosted $ctx "hold"
    Type-Text -Hwnd $ctx.Hwnd -Text "8"
    $chip = Get-HostedPoint -TracePath $tracePath -Name "chip0"
    if ($null -eq $chip) { throw "INFRA -- no chip0 in Content mode's layout" }
    Click-At -Hwnd $ctx.Hwnd -X $chip.X -Y $chip.Y
    $set  = Wait-LineAfter '\[content\] timing-set role=(\S*) hold=(\S+) transition=\S+ layoutDirty=(\d)' $from
    $text = Wait-LineAfter '\[content\] hosted .*\btext=(-?\d+),(-?\d+)' $from
    $results += Report ($null -ne $set -and $set[1] -eq $role -and $set[2] -eq "8" -and $null -ne $text) `
                       ("V11b: a click on an item writes the value and selects the item (set={0} text field={1})" -f
                        $(if ($set) { $set[0] } else { "none" }), ($null -ne $text))
    Sync-Editor -Hwnd $ctx.Hwnd

    # V12: a Timing change, then Design: one prompt; Don't save
    $null = Set-Hold $ctx "5"
    $prompts   = Count-Trace '\[content\] leave-prompt '
    $timingAsk = Count-Trace '\[content\] leave-prompt content=0 timing=1'
    $rollbacks = Count-Trace '\[content\] rolled-back .* layoutRestored=1'
    $designs   = Count-Trace '\[editor\] mode=Design'
    Click-EditorMode -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Design"
    $asked = (Count-Trace '\[content\] leave-prompt content=0 timing=1') -eq $timingAsk + 1 -and (Count-Trace '\[content\] leave-prompt ') -eq $prompts + 1
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_TAB
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $left = (Count-Trace '\[editor\] mode=Design') -eq $designs + 1 -and (Count-Trace '\[content\] rolled-back .* layoutRestored=1') -eq $rollbacks + 1
    $fileSame = [System.IO.File]::ReadAllText($profilePath) -eq $savedRaw
    $state = Saved-State
    Enter-Content $ctx
    $t = Timing
    $results += Report ($asked -and $left -and $fileSame -and $state -eq "Saved" -and (Current-Zone) -eq "Content:alerts" -and
                        $null -ne $t -and $t.Hold -eq "20" -and $t.HoldSet -eq "0") `
                       ("V12: one prompt, Don't save put Timing back (asked={0} left={1} file same={2} {3}; {4})" -f $asked, $left, $fileSame, $state, (Show-Timing $t))

    # V13: a Timing change and a content edit, then Design: one prompt for both; Save (Enter)
    $null = Set-Hold $ctx "5"
    Type-IntoFirstItem -Hwnd $ctx.Hwnd -TracePath $tracePath -Text "QQ"
    $prompts = Count-Trace '\[content\] leave-prompt content=1 timing=1'
    $designs = Count-Trace '\[editor\] mode=Design'
    Click-EditorMode -Hwnd $ctx.Hwnd -TracePath $tracePath -Label "Design"
    $asked = (Count-Trace '\[content\] leave-prompt content=1 timing=1') -eq $prompts + 1
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    Sync-Editor -Hwnd $ctx.Hwnd
    $e = Disk-Entry
    $results += Report ($asked -and (Count-Trace '\[editor\] mode=Design') -eq $designs + 1 -and $null -ne $e -and [double]$e.hold -eq 5 -and
                        [System.IO.File]::ReadAllText($contentPath).Contains("QQ") -and (Saved-State) -eq "Saved") `
                       ("V13: one prompt, Save wrote both (asked={0}; hold={1}; {2})" -f $asked, $(if ($e) { $e.hold } else { "-" }), (Saved-State))

    # V14: a Timing change, then closing the window: one prompt; Don't save closes the app
    Enter-Content $ctx
    $null = Set-Hold $ctx "6"
    $prompts = Count-Trace '\[content\] leave-prompt '
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_CLOSE, [IntPtr]0, [IntPtr]0) | Out-Null
    Sync-Editor -Hwnd $ctx.Hwnd
    $asked = (Count-Trace '\[content\] leave-prompt ') -eq $prompts + 1
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_TAB
    Press-Key -Hwnd $ctx.Hwnd -Vk $VK_RETURN
    $waited = 0
    while (-not $ctx.Process.HasExited -and $waited -lt 3000) { Start-Sleep -Milliseconds 20; $waited += 20 }   # poll interval
    $e = Disk-Entry
    $results += Report ($asked -and $ctx.Process.HasExited -and $null -ne $e -and [double]$e.hold -eq 5) `
                       ("V14: one prompt, Don't save closed the app (asked={0} exited={1} hold={2})" -f $asked, $ctx.Process.HasExited, $(if ($e) { $e.hold } else { "-" }))
}
finally {
    if ($null -ne $ctx) { Stop-Editor -Ctx $ctx }
    Remove-Item env:GLAZELINE_POISON_STALE -ErrorAction SilentlyContinue
    [System.IO.File]::WriteAllBytes($profilePath, $profileBackup)
    [System.IO.File]::WriteAllBytes($contentPath, $contentBackup)
    # The editor keeps content.gzl.bak read-only; lift that to restore it, then put it back.
    if ($null -ne $bakBackup) {
        if (Test-Path $bakPath) { (Get-Item -Force $bakPath).IsReadOnly = $false }
        [System.IO.File]::WriteAllBytes($bakPath, $bakBackup)
        (Get-Item -Force $bakPath).IsReadOnly = $true
    }
    elseif (Test-Path $bakPath) {
        (Get-Item -Force $bakPath).IsReadOnly = $false
        Remove-Item $bakPath -Force
    }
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
