# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — full-suite runner.
#
# Sweeps every non-underscore-prefixed .ps1 in tests/ as a scenario, runs each in a fresh
# pwsh process, accumulates pass/fail. Exit 0 on all-green, 1 on any FAIL, 2 on any INFRA.
# Used by slices that touch _helpers.ps1 (where helpers changes risk all scenarios) as the
# gate that catches cross-scenario regressions.
#
# Inclusion rule (the count math, so it stays unambiguous):
#   INCLUDE every `.ps1` in tests/ EXCEPT:
#     • Files whose name starts with `_` (underscore-prefix is the project convention for
#       libraries + templates, per README:57): _helpers.ps1                     — shared
#       library, dot-sourced by scenarios; not executable as a test on its own.
#       _template_inspector_scenario.ps1 — copy-me template.
#     • Explicit name excludes: smoke_dump.ps1                   — gate wrapper (takes a
#       -Scenario arg; not F42). run_all_f42.ps1                  — this file
#       (self-recurse).
#
# Every other `.ps1` IS a scenario. New scenarios need only follow the convention (no
# leading `_`, not the two explicit names above) — the runner picks them up automatically.
#
# Count audit:
#   Total .ps1 files in tests/  =  N
#   - 4 exclusions (the four listed above)
#   = (N - 4) scenarios
# The runner's "suite — K scenarios" line below MUST equal (filecount - 4); if it doesn't,
# the inclusion rule above is out of date and an audit is required (run the count by hand
# vs `ls *.ps1`).
#
# Each scenario runs serially — they share SetForegroundWindow + global input state, so
# parallel runs would corrupt each other.
#
# ─── Tag filtering ─────────────────────────────────
# Tag <tag>   Run only scenarios carrying the given tag (per the
#              s_tags map below). Output line prefixes with
#              "PARTIAL (K of N)" so partial-run results aren't
#              confused with full-suite results. Exit codes unchanged.
# Only <pat>  Run only scenarios whose name matches the substring (case-
#              insensitive). Same PARTIAL labeling. Useful for one-off
#              "rerun this exact scenario" loops during development.
# Changed     Run exactly the tests the changed files need, per tests\test_map.psd1: the files
#   [-Base r]  changed since r (default main: `git diff r...HEAD`) plus uncommitted and new
#              files. Each file adds the tags and tests its map entry names; tests\<name>.ps1
#              runs itself; tests\_<lib>.ps1 runs every test that names it. Layout format or
#              loading changes also run the layout baselines (smoke_dump.ps1 -Scenario
#              boot_default) and the round trips. A file the map doesn't know runs the whole
#              suite, and the runner says which one. -DryRun prints the plan without running.
#              Example:  pwsh -File tests\run_all_f42.ps1 -Changed -Base main
# PoisonStale Run every scenario with GLAZELINE_POISON_STALE=1: each layout run keeps
#              what it replaced (zones, editor rects, the strip's items and rects)
#              marked "#stale#" for one more run, so anything that holds on to them
#              across a compile reads obviously wrong data (render_layout.cpp).
#
# Tag map intent:
#   content      Content mode (entering it, editing, saving, leaving)
#   picker       opens color picker
#   inspector    drives inspector field edit / shadow effects / grid section
#   container    container add/del/copy/cut/paste/drag/select
#   zone         zone add/del/copy/cut/paste
#   grid         grid widget (matrix pick, scrub pills, gap shape)
#   paste        copy/cut/paste machinery
#   delete       delete machinery (any kind)
#   drag         drag-rearrange surface
#   core         baseline smoke / harness sanity
#   layout       compiled zone rects vs drawn rects, brand / clock reservation
#   pixels       reads captured strip pixels
#   widget       brand / clock as widgets: list, delete, add, clicks
#   selection    what a click selects and where the selection is drawn
#   structure    the editor's structure: Add placement, Container direction, Clear strip,
#                delete leaves nothing, drop landing
#   move         moving zones (Move left / right, drag) keeps every zone and its content
# Multi-tag scenarios appear in multiple lists. A scenario without a tag entry is reported
# as INFRA when filtering — keeps the map honest.
# ──────────────────────────────────────────────────────────────────────

param(
    [string]$Tag,
    [string]$Only,
    [switch]$PoisonStale,
    [switch]$Changed,
    [string]$Base = "main",
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot
$allScenarios = Get-ChildItem -Path $here -Filter "*.ps1" -File |
    Where-Object {
        $_.Name -notmatch '^_' -and
        $_.Name -ne 'smoke_dump.ps1' -and
        $_.Name -ne 'run_all_f42.ps1'
    } |
    Sort-Object Name

if ($allScenarios.Count -eq 0) {
    Write-Output "ERROR: no F42 scenarios found under $here"
    exit 2
}

# Scenario → tag-list map. Keep alphabetized for easy diffing.
$s_tags = @{
    'brand_clock_resize'                   = @('resize', 'chrome')
    'click_stack'                          = @('core', 'chrome')
    'brand_logo_replace'                   = @('chrome', 'undo')
    'canvas_center_fit'                    = @('viewport')
    'chrome_cache_pixels'                  = @('chrome', 'pixels', 'perf')
    'widget_positions'                     = @('chrome', 'layout')
    'widget_list'                          = @('chrome', 'widget')
    'left_list_icons'                      = @('structure', 'widget')
    'apply_text_color_all'                 = @('widget', 'inspector', 'undo')
    'read_only_layout'                     = @('core', 'widget', 'undo')
    'widget_add_strip'                     = @('chrome', 'widget', 'undo')
    'widget_delete_undo'                   = @('chrome', 'widget', 'delete', 'undo')
    'widget_click_layouts'                 = @('chrome', 'widget', 'selection')
    'structure_add_placement'              = @('structure', 'container', 'zone', 'widget', 'undo')
    'structure_flip_undo'                  = @('structure', 'container', 'inspector', 'undo')
    'structure_clear_reload'               = @('structure', 'delete', 'undo')
    'structure_delete_file'                = @('structure', 'delete', 'container', 'zone', 'widget', 'undo')
    'structure_landing_marker'             = @('structure', 'drag', 'container', 'undo')
    'structure_move_labels'                = @('structure', 'toolrail', 'move', 'undo')
    'structure_new_zone_name'              = @('structure', 'zone', 'inspector', 'undo')
    'structure_compact_add'                = @('structure', 'container', 'zone', 'widget', 'undo')
    'selection_no_cover'                   = @('selection', 'pixels')
    'selection_glow_handles'               = @('selection', 'pixels')
    'handle_contrast'                      = @('selection', 'pixels', 'resize')
    'soft_shadows'                         = @('chrome', 'selection', 'pixels')
    'fade_no_edge'                         = @('chrome', 'pixels')
    'widget_sides'                         = @('chrome', 'layout')
    'widget_shadow'                        = @('chrome', 'pixels')
    'widget_gap'                           = @('chrome', 'pixels')
    'clock_format'                         = @('chrome')
    'fade_keys'                            = @('chrome')
    'format2_roundtrip'                    = @('core', 'layout')
    'fade_effect'                          = @('chrome', 'pixels')
    'zone_fade_rest'                       = @('chrome', 'pixels')
    'labels_no_tint'                       = @('chrome', 'pixels')
    'strip_resize_height'                  = @('resize', 'undo')
    'strip_resize_width'                   = @('resize', 'undo')
    'strip_widget_items'                   = @('chrome', 'layout', 'resize')
    'strip_widgets_first_frames'           = @('chrome', 'layout', 'pixels')
    'resize_click_no_change'               = @('resize')
    'resize_every_side'                    = @('resize', 'chrome')
    'resize_every_side_nowindow'           = @('resize', 'grid', 'undo', 'layout')
    'resize_fill_stays_fill'               = @('resize')
    'resize_grid_span'                     = @('resize', 'grid')
    'resize_one_undo_step'                 = @('resize', 'undo')
    'resize_oversize_note'                 = @('resize')
    'resize_preview_matches_drop'          = @('resize', 'grid')
    'resize_side_cases'                    = @('resize', 'chrome', 'undo')
    'resize_typed_limit'                   = @('resize', 'inspector')
    'selection_tag_kind'                   = @('selection')
    'space_before'                         = @('resize', 'inspector', 'selection', 'undo')
    'tool_row_move_duplicate'              = @('toolrail', 'undo')
    'move_alerts_next_to_clock'            = @('toolrail', 'move', 'pixels')
    'move_headlines_left_of_alerts'        = @('toolrail', 'move', 'drag', 'pixels', 'undo')
    'move_every_zone'                      = @('toolrail', 'move', 'drag', 'widget', 'pixels', 'undo')
    'move_every_zone_nowindow'             = @('move', 'layout')
    'empty_strip_background'               = @('chrome', 'pixels')
    'solid_column_background'              = @('chrome', 'pixels')
    'startup_error_box'                    = @('core')
    'editor_exit_clean'                    = @('chrome', 'pixels')
    'add_container_basic'                  = @('container')
    'add_container_into_grid_grows'        = @('container', 'grid')
    'add_container_is_draft'               = @('container')
    'add_container_undo'                   = @('container')
    'add_zone_basic'                       = @('zone')
    'add_zone_into_grid_grows'             = @('zone', 'grid')
    'add_zone_is_draft'                    = @('zone')
    'add_zone_undo'                        = @('zone')
    'layout_undo_redo' = @('zone')
    'container_drag_candidate_arms'        = @('container', 'drag')
    'container_drag_is_draft'              = @('container', 'drag')
    'container_drag_undo_roundtrip'        = @('container', 'drag')
    'container_drag_within_parent_reorder' = @('container', 'drag')
    'copy_paste_container'                 = @('container', 'paste')
    'copy_paste_empty_container'           = @('container', 'paste')
    'copy_paste_undo'                      = @('container', 'paste')
    'copy_paste_zone'                      = @('zone', 'paste')
    'cut_container'                        = @('container', 'paste')
    'cut_paste_roundtrip_container'        = @('container', 'paste')
    'cut_paste_roundtrip_zone'             = @('zone', 'paste')
    'cut_paste_twice'                      = @('container', 'paste')
    'cut_zone'                             = @('zone', 'paste')
    'delete_container_subtree'             = @('container', 'delete')
    'delete_empty_container'               = @('container', 'delete')
    'delete_populated_proceed'             = @('container', 'delete')
    'delete_root_refused'                  = @('container', 'delete')
    'delete_undo'                          = @('container', 'delete')
    'delete_zone'                          = @('zone', 'delete')
    'drag_rebuild_refs'                    = @('zone', 'delete', 'undo')
    'f33_3_4_shadow_effects'               = @('inspector', 'picker')
    'inspector_cards'                      = @('inspector')
    'width_kind'                           = @('inspector', 'resize')
    'size_card_items'                      = @('inspector', 'resize', 'widget', 'undo')
    'size_fill_weight'                     = @('inspector', 'resize', 'undo')
    'size_typed_minimum'                   = @('inspector', 'resize', 'widget', 'undo')
    'size_strip'                           = @('inspector', 'resize', 'undo')
    'size_free'                            = @('inspector', 'resize', 'structure', 'undo')
    'undo_keeps_window_size'               = @('undo', 'resize', 'viewport', 'zone')
    'edits_keep_window_size'               = @('undo', 'resize', 'viewport', 'widget', 'chrome')
    'effect_cards'                         = @('inspector')
    'quick_bar'                            = @('inspector', 'content')
    'brand_panel'                          = @('inspector')
    'clock_colors'                         = @('inspector', 'widget', 'chrome', 'pixels', 'undo')
    'bg_edge_fade'                         = @('inspector', 'widget', 'chrome', 'pixels', 'undo')
    'brand_text_key'                       = @('inspector')
    'layout_text_color'                    = @('inspector', 'widget', 'chrome', 'pixels', 'undo')
    'widget_panels'                        = @('inspector', 'chrome', 'undo', 'picker')
    'zone_shadow_card'                     = @('inspector')
    'fade_cards'                           = @('inspector', 'chrome', 'undo')
    'content_mode'                         = @('content')
    'content_edit'                         = @('content')
    'content_cancel'                       = @('content')
    'content_state_isolation'              = @('content')
    'content_rename_dblclk'                = @('content', 'inspector')
    'content_reload'                       = @('content')
    'content_timing'                       = @('content')
    'content_slide_width'                  = @('content')
    'inspector_name_source'                = @('inspector')
    'focus_no_edit_doesnt_draft'           = @('inspector')
    'grid_gap_jsonshape'                   = @('grid')
    'grid_inspector_section'               = @('inspector', 'grid', 'picker')
    'grid_matrix_pick'                     = @('grid')
    'grid_scrub_pills'                     = @('grid')
    'nested_container_tab_select'          = @('container')
    'no_room_note'                         = @('resize')
    'paste_empty_clipboard_noop'           = @('paste')
    'paste_into_grid_grows'                = @('grid', 'paste')
    'prefix_field_editing'                 = @('inspector')
    'q3_branch3_double_enter'              = @('inspector')
    'smoke_roundtrip'                      = @('core')
    'capture_strip'                        = @('core', 'pixels')
    'capture_editor'                       = @('core', 'pixels')
    'about_version'                        = @('core')
}

# Map-vs-disk audit. If a scenario lives on disk but has no tag entry,
# fail INFRA so the map stays honest. The map's the canonical source
# for -Tag dispatch; an undocumented scenario silently dropping out of
# tag runs would be a hidden harness regression.
$missingTags = @()
foreach ($s in $allScenarios) {
    if (-not $s_tags.ContainsKey($s.BaseName)) {
        $missingTags += $s.BaseName
    }
}
if ($missingTags.Count -gt 0) {
    Write-Output ("ERROR: scenarios missing from tag map: {0}" -f ($missingTags -join ', '))
    Write-Output "Add an entry to s_tags in run_all_f42.ps1 (or remove the scenario)."
    exit 2
}

# Apply -Tag / -Only filters. PARTIAL flag drives output labeling +
# self-audit count rule (full-only).
$partial = $false
$scenarios = $allScenarios
if ($Tag) {
    $partial = $true
    $tagLower = $Tag.ToLower()
    $scenarios = $allScenarios | Where-Object {
        ($s_tags[$_.BaseName] | ForEach-Object { $_.ToLower() }) -contains $tagLower
    }
    if ($scenarios.Count -eq 0) {
        Write-Output ("ERROR: -Tag '$Tag' matched no scenarios. Available tags: " +
                      (($s_tags.Values | ForEach-Object { $_ } | Sort-Object -Unique) -join ', '))
        exit 2
    }
}
if ($Only) {
    $partial = $true
    $onlyLower = $Only.ToLower()
    $scenarios = $scenarios | Where-Object { $_.BaseName.ToLower() -like ("*$onlyLower*") }
    if ($scenarios.Count -eq 0) {
        Write-Output ("ERROR: -Only '$Only' matched no scenarios after tag filter.")
        exit 2
    }
}

# -Changed: the tests the changed files need (tests\test_map.psd1).
$runDump = $false
if ($Changed) {
    $repo = (Resolve-Path (Join-Path $here "..")).Path
    $map  = Import-PowerShellDataFile (Join-Path $here "test_map.psd1")
    $files = @()
    $files += @(& git -C $repo diff --name-only "$Base...HEAD")
    if ($LASTEXITCODE -ne 0) { Write-Output "ERROR: git diff against '$Base' failed"; exit 2 }
    $files += @(& git -C $repo diff --name-only HEAD)
    $files += @(& git -C $repo ls-files --others --exclude-standard)
    $files = @($files | Where-Object { $_ } | ForEach-Object { $_ -replace '\\', '/' } | Sort-Object -Unique)
    $like = { param($path, $globs) foreach ($g in @($globs)) { if ($path -like $g) { return $true } }; return $false }
    $wantTags = @{}; $wantNames = @{}; $fullWhy = @(); $unmapped = @()
    foreach ($f in $files) {
        if (& $like $f $map.Ignore) { continue }
        if (& $like $f $map.Full) { $fullWhy += $f; continue }
        $hit = $false
        if ($f -match '^tests/([^/_][^/]*)\.ps1$') {
            $n = $Matches[1]
            if ($n -eq 'smoke_dump') { $runDump = $true } elseif ($s_tags.ContainsKey($n)) { $wantNames[$n] = $true }
            $hit = $true
        } elseif ($f -match '^tests/(_[^/]*\.ps1)$') {
            $lib = $Matches[1]
            foreach ($s in $allScenarios) {
                if ((Get-Content $s.FullName -Raw).Contains($lib)) { $wantNames[$s.BaseName] = $true }
            }
            $hit = $true
        }
        foreach ($e in $map.Map) {
            if (-not (& $like $f $e.Paths)) { continue }
            foreach ($t in @($e.Tags))  { if ($t) { $wantTags[$t] = $true } }
            foreach ($n in @($e.Tests)) { if ($n) { $wantNames[$n] = $true } }
            $hit = $true
        }
        if (& $like $f $map.Dump) {
            $runDump = $true
            $wantNames['smoke_roundtrip'] = $true; $wantNames['format2_roundtrip'] = $true
            $hit = $true
        }
        if (-not $hit) { $unmapped += $f }
    }
    Write-Output ("Changed since {0}: {1} file(s)" -f $Base, $files.Count)
    foreach ($f in $fullWhy)  { Write-Output "  $f -> whole suite (Full in test_map.psd1)" }
    foreach ($f in $unmapped) { Write-Output "  $f -> not in test_map.psd1: whole suite" }
    if ($fullWhy.Count -gt 0 -or $unmapped.Count -gt 0) {
        $runDump = $true
        $scenarios = $allScenarios
    } else {
        $partial = $true
        $scenarios = @($allScenarios | Where-Object {
            $wantNames.ContainsKey($_.BaseName) -or
            @($s_tags[$_.BaseName] | Where-Object { $wantTags.ContainsKey($_) }).Count -gt 0
        })
        Write-Output ("  tags: {0}" -f $(if ($wantTags.Count) { ($wantTags.Keys | Sort-Object) -join ', ' } else { "-" }))
        Write-Output ("  tests: {0}" -f $(if ($wantNames.Count) { ($wantNames.Keys | Sort-Object) -join ', ' } else { "-" }))
    }
    if ($runDump) { Write-Output "  + layout baselines (smoke_dump.ps1 -Scenario boot_default)" }
    if ($scenarios.Count -eq 0 -and -not $runDump) { Write-Output "Nothing to run."; exit 0 }
    if ($DryRun) {
        Write-Output ("Would run {0} of {1}:" -f $scenarios.Count, $allScenarios.Count)
        foreach ($s in $scenarios) { Write-Output "  $($s.BaseName)" }
        exit 0
    }
}

$total = $allScenarios.Count
$count = $scenarios.Count
if ($partial) {
    $filt = @()
    if ($Changed) { $filt += "-Changed -Base $Base" }
    if ($Tag)  { $filt += "-Tag $Tag" }
    if ($Only) { $filt += "-Only $Only" }
    Write-Output ("F42 suite — PARTIAL ({0} of {1} scenarios; filter: {2})" -f $count, $total, ($filt -join ' '))
} else {
    Write-Output ("F42 suite — {0} scenarios" -f $count)
}
if ($PoisonStale) {
    $env:GLAZELINE_POISON_STALE = "1"   # every scenario's pwsh and app inherit it
    Write-Output "GLAZELINE_POISON_STALE=1"
}
Write-Output ("─" * 70)

# Backstop: whatever a scenario does, the clipboard ends the run as it started.
. (Join-Path $PSScriptRoot "_helpers.ps1")
$userClipboard = Save-UserClipboard

$results = @()
$start = Get-Date

if ($runDump) {
    Write-Host -NoNewline ("  {0,-50}" -f "smoke_dump (boot_default)")
    $t0 = Get-Date
    $output = & pwsh -NoProfile -File (Join-Path $here "smoke_dump.ps1") -Scenario boot_default 2>&1
    $code = $LASTEXITCODE
    $dt = ((Get-Date) - $t0).TotalSeconds
    $label = switch ($code) { 0 { "PASS" } 1 { "FAIL" } default { "INFRA" } }
    Write-Host ("  {0}  ({1:N1}s)" -f $label, $dt)
    $results += @{ Name = "smoke_dump"; Code = $code; Label = $label; Time = $dt; Output = $output }
}

foreach ($s in $scenarios) {
    $name = $s.BaseName
    Write-Host -NoNewline ("  {0,-50}" -f $name)
    $t0 = Get-Date
    # Fresh pwsh per scenario — isolates Add-Type state, env vars,
    # SetForegroundWindow side effects. -File so the scenario script
    # runs as if invoked directly (matches the per-scenario contract).
    $output = & pwsh -NoProfile -File $s.FullName 2>&1
    $code = $LASTEXITCODE
    $dt = ((Get-Date) - $t0).TotalSeconds
    $label = switch ($code) {
        0       { "PASS" }
        1       { "FAIL" }
        default { "INFRA" }
    }
    Write-Host ("  {0}  ({1:N1}s)" -f $label, $dt)
    $results += @{ Name = $name; Code = $code; Label = $label; Time = $dt; Output = $output }
}

$dtTotal = ((Get-Date) - $start).TotalSeconds

# ── Summary ───────────────────────────────────────────────────────────
$pass  = ($results | Where-Object { $_.Code -eq 0 }).Count
$fail  = ($results | Where-Object { $_.Code -eq 1 }).Count
$infra = ($results | Where-Object { $_.Code -gt 1 }).Count

Write-Output ""
Write-Output ("─" * 70)
if ($partial) {
    Write-Output ("F42 SUITE  PARTIAL ({0:N1}s)  ({1} of {2})" -f $dtTotal, $count, $total)
} else {
    Write-Output ("F42 SUITE  ({0:N1}s)" -f $dtTotal)
}
Write-Output ("  PASS  : {0}" -f $pass)
Write-Output ("  FAIL  : {0}" -f $fail)
Write-Output ("  INFRA : {0}" -f $infra)

if ($fail -gt 0 -or $infra -gt 0) {
    Write-Output ""
    Write-Output "FAIL / INFRA scenarios:"
    foreach ($r in $results | Where-Object { $_.Code -ne 0 }) {
        Write-Output ("  {0,-50} {1}" -f $r.Name, $r.Label)
        # Last few output lines for quick diagnosis. Full output is
        # discarded (per-scenario _runs\<name>.log carries the trace).
        $tail = $r.Output | Select-Object -Last 8
        foreach ($line in $tail) {
            Write-Output ("      | {0}" -f $line)
        }
    }
}

Restore-UserClipboard $userClipboard

if ($infra -gt 0) { exit 2 }
if ($fail  -gt 0) { exit 1 }
exit 0
