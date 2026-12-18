# Tests

| Tests | Script | What they catch |
|---|---|---|
| Layout baselines | `smoke_dump.ps1` | Layouts that compile to different rectangles |
| Content round trip | `smoke_roundtrip.ps1` | Saves that change or lose content |
| Editor tests (F42) | `run_all_f42.ps1`, or any one script | Broken editor interactions |

They need a build (`build.bat`). All of them use the layouts and content in `fixtures/data`, never
the ones in `assets`. The editor tests open real windows and need the keyboard and mouse left alone.

---

## Layout baselines

```powershell
# Diff current dumps vs baseline:
./smoke_dump.ps1 -Scenario boot_default

# Regenerate baseline after an intentional change:
./smoke_dump.ps1 -Scenario boot_default -Bless
```

Exits 0 on PASS, 1 on FAIL (some files differ), 2 on infra error (no
exe, no baseline, glazeline crashed).

Baselines live in `baselines/<scenario>/` and are tracked in git.
`tests/baselines/** -text` in `.gitattributes` prevents the
autocrlf rewrite that would break a fresh-clone byte compare.

**To add a new scenario:** decide what env vars set up that scenario,
extend `smoke_dump.ps1` to honor them (or use the same env shape if
boot-state is enough), run `-Bless` to seed the baseline, commit
baseline + script change together.

---

## Editor tests

Each scenario is a self-contained PowerShell file that:

1. Dot-sources `_helpers.ps1` (one shared library — fix once, applies
   to every scenario).
2. Calls `Boot-Editor` to launch glazeline with
   `GLAZELINE_INSPECTOR_TRACE=1` and a known starting profile.
3. Posts synthetic input via `Click-At` / `Click-Field` / `Press-Key`
   / `Type-Text`.
4. Asserts on the resulting trace lines via `Expect-Trace` /
   `Refute-Trace`.
5. Tears down via `Stop-Editor` in a finally block.

The template `_template_inspector_scenario.ps1` (underscore-prefixed so
it doesn't get picked up by a hypothetical "run all" sweep) shows the
shape. Copy it and fill in the inputs + assertions.

### Trace line vocabulary

The `GLAZELINE_INSPECTOR_TRACE` channel emits to the path in
`GLAZELINE_TRACE_LOG`. Six line shapes (regexes for assertion use):

```
focus-enter field=<id> profile=<n> zone="<zone>" caret=<n> anchor=<n>
focus-reclick field=<id> caret=<n> prev-caret=<n>
cancel field=<id> profile=<n> zone="<zone>"
commit field=<id> buffer="<typed>" profile=<n> branch=<branch> committed=<0|1> mutated=<0|1> noop=<0|1>
field-rect field=<id> profile=<n> zone="<zone>" x=<n> y=<n> w=<n> h=<n>
header-rect key=<section-key> collapsed=<0|1> x=<n> y=<n> w=<n> h=<n>
```

`branch=` is one of: `parse-failed`, `fade-font-scroll`,
`root-container`, `layout-child`, `effects-num`, `dropdown`,
`effects-toggle` (covers every commit path in
`InspectorCommitFocusedField`, `InspectorCommitDropdown`, and
`InspectorToggleEffectsEnabled`).

A separate line shape exists for the F33-3/4 create-on-edit path
(allocates a per-zone Effects override on first edit):

```
effects-override-created field=<id> profile=<n> zone="<zone>" kind=<background|overlay|shadow>
```

Field IDs (the `field=` value) are stable wide-strings from
`InspectorFieldName` in `editor_inspector.cpp` (PositionX, PositionY,
SizeW, SizeH, RoleId, ZoneId, AlignmentDropdown, SyncGroup,
RenderModeDropdown, EdgesLeft/Right/Top/Bottom,
FadeEdgesLeft/Right, FadeWidth, FontSize, ScrollSpeed,
ShadowSide, ShadowWidth, ShadowAlpha, OverlayOpacity,
BackgroundEnabled, OverlayEnabled, ShadowEnabled). Renaming
these is a breaking change for every scenario script — keep stable.

### Waiting, not sleeping

A test waits for the app, not for a fixed time (`_helpers.ps1`):

- `Sync-Editor $hwnd` posts the test sync key (an F24 key-up, only with
  `GLAZELINE_INSPECTOR_TRACE`) and waits for the app's `[test] sync n=N` line: every message
  posted before it has been handled, a whole frame drawn since, and no rect line is still
  changing. Use it after input, before reading rects or files.
- `Wait-Trace $trace $pattern -Since (Get-TraceMark $trace)` waits for a line the app writes
  when something happens later on its own (a file reload, a timer).
- `Wait-Until { ... }` polls any other condition (a file written, the process gone).

All three fail the test with a `WAIT TIMEOUT` line when the wait runs out. A fixed
`Start-Sleep` is only for time itself (a fade, a clock tick, a double-click interval, a capture
window, real-cursor input); each one says why in a comment.

### Running only what a change needs

```powershell
pwsh -File tests\run_all_f42.ps1 -Changed              # files changed since main
pwsh -File tests\run_all_f42.ps1 -Changed -Base HEAD~3 # or since any ref
pwsh -File tests\run_all_f42.ps1 -Changed -DryRun      # print the plan only
```

`test_map.psd1` lists which test tags and tests each source path needs. Committed, uncommitted
and new files all count. A changed test runs itself; a changed `_library.ps1` runs every test
that uses it; layout format and loading changes add the layout baselines and round trips. A
file the map doesn't know runs the whole suite and the runner names it: add it to the map.

`move_every_zone_nowindow.ps1` runs without a window (dump and re-save modes), so it needs no
screen; `move_every_zone.ps1` keeps the moves that need one.

### Adding a test

1. Copy `_template_inspector_scenario.ps1` to a name that says what it covers.
2. Write one `Expect-Trace` or `Refute-Trace` line per thing to check.
3. Add it to the tag map in `run_all_f42.ps1`.
4. Make sure it fails without your change and passes with it.
