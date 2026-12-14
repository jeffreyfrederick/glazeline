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

### Adding a test

1. Copy `_template_inspector_scenario.ps1` to a name that says what it covers.
2. Write one `Expect-Trace` or `Refute-Trace` line per thing to check.
3. Add it to the tag map in `run_all_f42.ps1`.
4. Make sure it fails without your change and passes with it.
