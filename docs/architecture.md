# Architecture

Glazeline is a single Win32 process that draws with Direct2D and DirectWrite.

## Four separate concerns

| Concern | Owns | Source |
|---|---|---|
| Layout | Where zones go | `assets/profiles`, `src/layout` |
| Typography | Fonts, sizes, weights | `src/render/render_text` |
| Compositing | Backgrounds, overlays, shadows | `src/render/render_layout`, `render_brushes` |
| Content | What is shown | `assets/content.scl`, `src/markup`, `src/content` |

They stay independent: resizing a zone never changes a font size, and editing content never moves a
zone.

## From file to frame

1. A worker thread notices a changed content file, parses it and loads its images.
2. The render thread picks up the finished result between two frames, measures the text once and
   caches the layouts.
3. `ApplyFullLayoutPipeline` compiles the profile's containers into zone rectangles. It runs when the
   layout or content changes, never per frame.
4. `Render` advances each zone by the elapsed time and draws: zone backgrounds and content in
   declared order, then overlays, then the brand panel and the clock.

Positions are floating point and depend on elapsed time, not on the number of frames. Nothing in the
frame path allocates per frame or recreates graphics resources. If the graphics device is lost, the
next frame rebuilds everything that was bound to it.

## Editor

The editor draws in the same window around the live canvas. Edits change the in-memory profile and
run the same layout pipeline; a snapshot of the saved state is the basis for "unsaved" markers and
for discarding. The content editor opens in its own window and writes `content.scl` through the
serializer in `src/markup/markup_serialize.cpp`.

Editor panels use [Clay](https://github.com/nicbarker/clay) to compute rectangles. Clay is not used
for the strip itself.

## Environment variables

These exist for tests and profiling.

| Variable | Effect |
|---|---|
| `GLAZELINE_DATA_DIR` | Read and write profiles, content and settings here instead of `assets` |
| `GLAZELINE_EDITOR_MODE=1` | Start in the editor |
| `GLAZELINE_LAYOUT_DUMP_DIR` | Write every compiled layout to this folder and exit |
| `GLAZELINE_CONTENT_ROUNDTRIP=1` | Check that `content.scl` survives a save unchanged and exit |
| `GLAZELINE_PERF=N` | Log the timing of every Nth frame next to the content file |
