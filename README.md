# Glazeline

A smooth, configurable news ticker for Windows, with a built-in editor.

![Glazeline running the Ticker layout](docs/images/ticker-strip.png)

Glazeline puts a borderless strip on your desktop and fills it with headlines, badges, icons and
live values. Content lives in a plain text file that updates the strip as soon as you save it. Press
**F3** and the strip turns into an editor, with modes for the design and the content: rearrange and
resize zones, the brand and the clock, and edit what each zone shows, in place.

- **Smooth.** Time-based motion at your monitor's refresh rate, with real font metrics and no jumps
  when the text loops.
- **Flexible.** Rows, columns and grids, nested as deep as you need, from a single line to a full
  dashboard.
- **Live.** Change content or values in any editor or script and the strip follows.
- **Editable.** Drag, resize, recolor and retype directly on the running strip, with undo and redo.
- **Self-contained.** Native C++ on Direct2D and DirectWrite. No runtime to install.

## Get started

You need Windows 10 or 11, 64-bit.

**Download:** get the zip from the
[latest release](https://github.com/jeffreyfrederick/glazeline/releases/latest), unpack it anywhere
you can write files, and run `glazeline.exe`.

**Build from source:** install Visual Studio 2019 or later (or the Build Tools) with the *Desktop
development with C++* workload, then:

```bat
git clone https://github.com/jeffreyfrederick/glazeline.git
cd glazeline
build.bat
build\glazeline.exe
```

`build.bat` finds Visual Studio by itself. `build.bat debug` makes a build with symbols.

## Using it

Right-click the strip to switch layouts, keep it on top, snap it to screen edges, or quit. Drag it
to move it.

| Layout | What it is |
|---|---|
| **Ticker** | Brand panel, scrolling headlines, clock |
| **Ticker with Alerts** | A fixed alert zone beside the headlines |
| **Dashboard** | Three tiles above a ticker |

### Change the content

Open `assets/content.gzl` and edit it:

```xml
<zone id="headlines">
  <group>
    <slide mode="ticker">
      <badge type="bulletin">NEW</badge>
      <text>Text, badges, icons and live values, side by side</text>
      <asset src="cloud-sun.svg" width="24" height="24"/>
      <variable token="weather.temperature"/>
    </slide>
  </group>
</zone>
```

Save, and the strip updates. Any [Lucide](https://lucide.dev/icons) icon works by file name; your own
images go in `assets/images`. Values such as `weather.temperature` come from `assets/values.gzl`,
which a script can rewrite at any time. See [Content](docs/content.md) for every tag.

### Edit on the strip

![The layout editor](docs/images/layout-editor.png)

Press **F3**. The editor opens in the same window, with two modes on the top bar: **Design**
arranges the strip, and **Content** edits what a zone shows (or double-click the zone). In Design:

- **Layout list:** on the left, everything on the strip, with its size and how many pixels are free.
- **Add:** a zone, a container, or the brand or clock when it isn't on the strip.
- **Brand and clock:** items like any other; select and resize them on the canvas, and change their
  text, colors and the brand's logo.
- **Moving and resizing:** click an item to select it and drag a zone to move it; every side of every
  item drags, from the handle that shows on the side nearest the pointer.
- **Size card:** on the right, makes the width and height Fixed or Fill; nothing goes below 24 px.
- **Space:** shows the room kept beside an item, which you can drag on the canvas or clear.
- **Developer view:** on the tool row, shows the engine's names and raw values.

Layout changes stay a draft until you press **Ctrl+S**.

| Key | Action |
|---|---|
| F3 | Open or close the editor |
| F2 | Labels: show or hide a name tag on every item |
| Ctrl+S | Save the layout |
| Ctrl+Z / Ctrl+Y | Undo / redo |
| Ctrl+X / Ctrl+C / Ctrl+V / Del | Cut / copy / paste / delete |
| `[` / `]` / `\` | Previous zone / next zone / clear selection |
| Space + drag | Pan the canvas |
| Shift+1 / Shift+0 / Shift+2 | Fit / actual size / zoom to selection |
| Tab, Up, Down | Next field, step a number (Shift steps by 10) |

Layouts are JSON files in `assets/profiles`, so you can also edit them by hand. See
[Layouts](docs/layouts.md).

## If something looks wrong

- **Content doesn't update.** Right-click the strip. If *Content problem…* is in the menu, it names
  the line to fix. The full list is in `assets/content.gzl.log`.
- **An image is missing.** Check that the file is in `assets/images` or `assets/icons`, with the same
  name as in `src`.
- **Start over.** Close Glazeline and delete `assets/settings.json` to reset the window and the
  chosen layout.

## Project

| Path | Contents |
|---|---|
| `src/` | The application. `main.cpp` owns the window and frame loop; see [Architecture](docs/architecture.md) |
| `assets/` | Content, layouts, fonts and icons |
| `docs/` | Reference documentation |
| `tests/` | Layout baselines and scripted editor tests |

Bug reports and pull requests are welcome; start with [CONTRIBUTING.md](CONTRIBUTING.md).

## License

Glazeline is licensed under either of

- [Apache License, Version 2.0](LICENSE-APACHE)
- [MIT License](LICENSE-MIT)

at your option.

Unless you explicitly state otherwise, any contribution you intentionally submit for inclusion in
Glazeline, as defined in the Apache-2.0 license, is dual licensed as above, without any additional terms
or conditions.

The fonts, icons and layout library it ships with have their own licenses, listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
