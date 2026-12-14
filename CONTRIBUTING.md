# Contributing

Thanks for helping. For anything larger than a small fix, please open an issue first so we can agree
on the approach.

## Build and test

`build.bat` builds `build\glazeline.exe`; see the [README](README.md#get-started) for what you need.
The tests use PowerShell 7:

```powershell
tests\smoke_dump.ps1 -Scenario boot_default   # layouts compile to the same rectangles
tests\smoke_roundtrip.ps1                     # content survives a save unchanged
tests\run_all_f42.ps1                         # scripted editor tests
```

The first two run anywhere and also run on every pull request. The editor tests open real windows, so
leave the mouse and keyboard alone while they run. [tests/README.md](tests/README.md) explains how to
add one.

## Guidelines

- Motion comes first. Nothing in the frame path should allocate, load files or recreate graphics
  resources.
- Keep layout, typography, compositing and content separate; see
  [docs/architecture.md](docs/architecture.md).
- Measure text with DirectWrite. Don't estimate widths from string length.
- Use the spacing tokens (4, 8, 12, 16, 24, 32) in editor panels.
- No new dependencies without discussing them first.
- Add a test when you fix a bug that can be scripted, and a line to [CHANGELOG.md](CHANGELOG.md) when
  users will notice the change.
