# Changelog

## Unreleased

## 0.2.0

**Upgrading from 0.1:** unpack this release into a new folder rather than over the old one. Old
`.scl` content files are not read; rename them to `.gzl`. Layouts saved by 0.2 do not open in
0.1.1.

- Content and values files use the `.gzl` extension: `content.gzl`, `values.gzl`. Rename your own
  files; the old extension is no longer read
- Licensed under MIT OR Apache-2.0, at your option
- Layouts are saved in format 2: the strip holds the zones, the brand and the clock as items.
  Older layouts still load and are saved in format 2
- 0.1.1 can't open layouts saved in format 2.
- An older layout whose layout section can't be read opens read-only, with a banner that says
  why; the editor no longer saves it
- The editor is redesigned: dark glass panels, pill controls and plain words on screen
- One window with Design and Content modes on the top bar. The separate content window is gone;
  double-click a zone to edit what it shows
- Content mode also sets the time on each slide and the time to change slides
- The Layout list on the left shows everything on the strip with an icon for what it is, its size
  and the pixels left free. Add puts in a zone, a container, or the brand or clock
- The brand and clock are items on the strip: select, resize and delete them on the canvas, with
  undo, and edit their text and the brand's logo
- Brand and clock text colors are saved in each layout, with Apply to all layouts to copy one
  to every layout
- The clock gets Colors and a Background card; both the brand and clock backgrounds can fade out at
  an edge (Edge fade)
- Overlay, Shadow and Fade cards on every zone, the brand and the clock
- Size card on every item: width and height, each Fixed or Fill, with a Share for Fill items. Nothing
  goes below 24 px, and the card says how much room is free
- Space: the room kept beside an item shows on the canvas and in the Size card, and can be dragged
  or cleared
- Every side of every item drags, from a pill handle on the side nearest the pointer; the size
  shows while dragging
- Containers are Across or Stacked and can be flipped; Clear strip empties the strip
- Developer view shows the engine's names and raw values; they are hidden otherwise
- Capture mode (`GLAZELINE_CAPTURE_DIR` and the other `GLAZELINE_CAPTURE_*` variables) draws the
  strip, or the whole editor window with `GLAZELINE_CAPTURE_EDITOR=1`, offscreen to numbered PNG
  files on a fixed clock
- Fixed: a solid strip background color in `colors.json` stopped Glazeline from starting
- The About box shows the version number, and the program file carries it too
- Each release has a SHA-256 checksum file beside the zip, to check the download
- The clock's shipped overlay is lighter (30%), so a clock background color shows; the clock's
  Background card says the Overlay card draws over it
- If Glazeline can't start, its error box comes to the front and says in plain words what failed,
  such as a layout's fonts or its height

## 0.1.1

- Fixed a visible seam where text scrolls past the brand panel
- Starter layouts use the original glossy black background

## 0.1.0

First public release.

- Multi-zone ticker with rows, columns and grids, driven by JSON layouts
- Content in a small markup format, with live reload and live values
- Layout editor (F3) with drag, resize, undo, redo, cut, copy and paste
- Content editor for slides, text, badges, images and variables
- Starter layouts: Ticker, Ticker with Alerts, Dashboard
