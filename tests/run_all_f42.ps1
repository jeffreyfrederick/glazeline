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
#
# Tag map intent:
#   dock         touches dock window (open/state/content edit/persistence)
#   picker       opens color picker
#   inspector    drives inspector field edit / shadow effects / grid section
#   container    container add/del/copy/cut/paste/drag/select
#   zone         zone add/del/copy/cut/paste
#   grid         grid widget (matrix pick, scrub pills, gap shape)
#   paste        copy/cut/paste machinery
#   delete       delete machinery (any kind)
#   drag         drag-rearrange surface
#   core         baseline smoke / harness sanity
# Multi-tag scenarios appear in multiple lists. A scenario without a tag entry is reported
# as INFRA when filtering — keeps the map honest.
# ──────────────────────────────────────────────────────────────────────

param(
    [string]$Tag,
    [string]$Only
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
    'delete_populated_cancel'              = @('container', 'delete')
    'delete_populated_confirm_appears'     = @('container', 'delete')
    'delete_populated_proceed'             = @('container', 'delete')
    'delete_root_refused'                  = @('container', 'delete')
    'delete_undo'                          = @('container', 'delete')
    'delete_zone'                          = @('zone', 'delete')
    'dock_animation_dropdown'              = @('dock')
    'dock_color_swatch'                    = @('dock', 'picker')
    'dock_content_cancel'                  = @('dock')
    'dock_content_edit'                    = @('dock')
    'dock_content_header_hits'             = @('dock')
    'dock_open_close'                      = @('dock')
    'dock_content_editor' = @('dock')
    'dock_persistence'                     = @('dock')
    'dock_rename_dblclk'                   = @('dock')
    'dock_state_isolation'                 = @('dock')
    'f33_3_4_shadow_effects'               = @('inspector', 'picker')
    'focus_no_edit_doesnt_draft'           = @('dock')
    'grid_gap_jsonshape'                   = @('grid')
    'grid_inspector_section'               = @('inspector', 'grid', 'picker')
    'grid_matrix_pick'                     = @('grid')
    'grid_scrub_pills'                     = @('grid')
    'nested_container_tab_select'          = @('container')
    'paste_empty_clipboard_noop'           = @('paste')
    'paste_into_grid_grows'                = @('grid', 'paste')
    'prefix_field_editing'                 = @('inspector')
    'q3_branch3_double_enter'              = @('inspector')
    'smoke_roundtrip'                      = @('core')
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

$total = $allScenarios.Count
$count = $scenarios.Count
if ($partial) {
    $filt = @()
    if ($Tag)  { $filt += "-Tag $Tag" }
    if ($Only) { $filt += "-Only $Only" }
    Write-Output ("F42 suite — PARTIAL ({0} of {1} scenarios; filter: {2})" -f $count, $total, ($filt -join ' '))
} else {
    Write-Output ("F42 suite — {0} scenarios" -f $count)
}
Write-Output ("─" * 70)

$results = @()
$start = Get-Date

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

if ($infra -gt 0) { exit 2 }
if ($fail  -gt 0) { exit 1 }
exit 0
