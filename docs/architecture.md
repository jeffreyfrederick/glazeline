# Architecture

Glazeline is a single Win32 process that draws with Direct2D and DirectWrite.

## Four separate concerns

| Concern | Owns | Source |
|---|---|---|
| Layout | Where zones go | `assets/profiles`, `src/layout` |
| Typography | Fonts, sizes, weights | `src/render/render_text` |
| Compositing | Backgrounds, overlays, shadows | `src/render/render_layout`, `render_brushes` |
| Content | What is shown | `assets/content.gzl`, `src/markup`, `src/content` |

They stay independent: resizing a zone never changes a font size, and editing content never moves a
zone.

## From file to frame

1. A worker thread notices a changed content file, parses it and loads its images.
2. The render thread picks up the finished result between two frames, measures the text once and
   caches the layouts.
3. `ApplyFullLayoutPipeline` compiles the profile's containers into zone rectangles. It runs when the
   layout or content changes, never per frame.
4. `Render` advances each zone by the elapsed time and draws: zone backgrounds and content in
   declared order (a zone that fades draws only its content through one reused layer with an
   opacity mask), then overlays, then the brand panel (its overlay on top) and the clock.

Positions are floating point and depend on elapsed time, not on the number of frames. Nothing in the
frame path allocates per frame or recreates graphics resources. If the graphics device is lost, the
next frame rebuilds everything that was bound to it.

## Editor

The editor draws in the same window around the live canvas. Edits change the in-memory profile and
run the same layout pipeline; a snapshot of the saved state is the basis for "unsaved" markers and
for discarding. Content mode edits a zone's slides in the same window (double-click a zone, or
choose Content on the top bar) and writes `content.gzl` through the serializer in
`src/markup/markup_serialize.cpp`.

The Design frame, from top to bottom:

| Part | What it holds | Source |
|---|---|---|
| Top bar | File, Edit, View and Help menus, the layout picker, the Design and Content modes, undo and redo, the saved state | `src/editor/editor_chrome.cpp` |
| Tool row | Select and the selection tools; Labels, Grid, Gaps and Developer view | `src/editor/editor_chrome.cpp` |
| Left panel | The Layout list (the strip's tree, sizes, free pixels) and the Add buttons | `src/editor/editor_left_panel.cpp` |
| Canvas | The live strip, with the selection, side handles, name tag and quick bar on top | `src/main.cpp`, `src/editor/editor_chrome.cpp`, `src/editor/editor_overlay.cpp` |
| Right panel | Cards for the selected item: Size, Text, Background, Overlay, Shadow, Fade and the rest | `src/editor/editor_inspector.cpp` |
| Status line | The layout's name, the selection's path, and notes such as content errors | `src/editor/editor_chrome.cpp` |

The brand and clock are items on the strip like zones (`src/editor/editor_widgets.cpp`), selected
and resized on the canvas with the same handles. Developer view only changes what the panels show:
engine names and raw values instead of plain words.

Editor panels use [Clay](https://github.com/nicbarker/clay) to compute rectangles. Clay is not used
for the strip itself.

The editor draws only when something changes or moves. A frame that draws the whole window keeps
the finished picture; while nothing outside the strip changes (no input for two seconds, no fade
running, no menu open, same view and selection), the next frames copy that picture and redraw only
the strip region, with the selection and guides on top of it. See "Retained editor chrome" in
`src/main.cpp`. The selection tag and quick bar keep their text layouts and rectangles until the
selection, its size, the view or the pills change; on those frames only the parts that reach the
strip region are drawn (usually just their shadows).

## Environment variables

These exist for tests and profiling.

| Variable | Effect |
|---|---|
| `GLAZELINE_DATA_DIR` | Read and write profiles, content and settings here instead of `assets` |
| `GLAZELINE_EDITOR_MODE=1` | Start in the editor |
| `GLAZELINE_LAYOUT_DUMP_DIR` | Write every compiled layout to this folder and exit |
| `GLAZELINE_CONTENT_ROUNDTRIP=1` | Check that `content.gzl` survives a save unchanged and exit |
| `GLAZELINE_PERF=N` | Log the timing of every Nth frame next to the content file |
| `GLAZELINE_CHROME_CACHE=0` | Editor: draw the whole window every frame (no kept picture) |
| `GLAZELINE_CAPTURE_DIR` | Draw the strip offscreen into numbered PNG files here and exit; the other `GLAZELINE_CAPTURE_*` settings are listed at `CaptureState` in `src/main.cpp` |
| `GLAZELINE_CAPTURE_EDITOR=1` | Capture the whole editor window in Design instead of the strip; `GLAZELINE_CAPTURE_SIZE=WxH` sets the window size (default 1600x900), `GLAZELINE_CAPTURE_SELECT` the zone to select and `GLAZELINE_CAPTURE_POINTER=x,y` a pretend pointer, so a side handle shows |
