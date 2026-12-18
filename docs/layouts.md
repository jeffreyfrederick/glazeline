# Layouts

Each file in `assets/profiles` is one layout. It says how big the strip is, which zones it has, where
they go and how they look. The editor (F3) writes these files; you can also edit them by hand and
restart. `_template.json` supplies defaults and is not a layout itself.

```json
{
  "format": 2,
  "name": "Ticker with Alerts",
  "strip": {
    "width": 1280,
    "height": 48,
    "direction": "across",
    "items": [
      { "zone": "alerts", "width": 240 },
      { "zone": "headlines" },
      { "widget": "clock", "width": 140 }
    ]
  },
  "zones": [
    { "role": "alerts", "id": "alerts", "layout_mode": "static", "align": "center" },
    { "role": "headlines", "id": "headlines" }
  ]
}
```

This is layout format 2. Files without `"format"` are the older format 1 (`profile_layout`,
`container_width`, `brand_chrome`, `chrome` and so on): they still load, and the editor saves them in
format 2. Glazeline 0.1.1 and earlier can't open format 2. A format 1 file whose `profile_layout`
can't be read opens read-only: the editor says why in a banner, takes no edits and never saves the
file, so fix it by hand or start a new layout.

## Strip

`strip` is the whole strip and everything on it.

| Field | Meaning |
|---|---|
| `width`, `height` | Size in pixels; `"fill"` uses `runtime_window` from `assets/config.json` |
| `direction` | `across` (default) or `stacked`: how its items are laid out |
| `gap`, `padding` | Space between items, and inside the strip's edges, in pixels |
| `items` | What is on the strip, in order: zones, containers, the brand and the clock |

The brand and the clock are items too, `{ "widget": "brand" }` and `{ "widget": "clock" }`, at the
start or the end of the strip's items; leave one out to take it off the strip. Their own settings sit
on the item:

| Field | Meaning |
|---|---|
| `width` | Width in pixels |
| `gap` | How far content beside it stays away when it comes to rest; zones still start at its edge |
| `image` | Brand: the logo, `{ "path": "assets/images/logo.svg", "width": 0, "alignment": "center" }` |
| `text` | Brand: text when it has no logo; `GLAZELINE` when absent |
| `padding`, `alignment` | `{ "left", "right" }` inside the panel, and `left`, `center` or `right` |
| `hours`, `seconds` | Clock: `12` or `24`, and `true` to show seconds |
| `color` | The text color for this layout, e.g. `"#FFD700"`; without it, `brand.color` or `clock.color` from `assets/colors.json` |

A format 1 file's `brand_chrome.color` and `clock_chrome.color` are read the same way and saved as
the items' `color`. The editor writes `color` only once you pick a color in a Text card; opening and
saving a layout without picking one leaves it out, and the editor never writes `colors.json`.

When the brand and clock are wider than the strip, the zones get no room, the one that runs past the
strip's end is cut off there, and the editor's status line says so ("The brand and clock are wider
than the strip (300 of 280 px)."). The layout still loads.

## Zones

| Field | Meaning |
|---|---|
| `id` | Unique name, used by the strip's items |
| `role` | Which content the zone shows: the zone `id` in `content.gzl` |
| `layout_mode` | `ticker` (default) or `static` |
| `align` | `left`, `center` or `right`, for slides that fit |
| `font_size`, `scroll_speed` | Override the defaults for this zone |
| `sync_group` | Zones with the same value change slides together |

## Placement

An item is exactly one of:

- a zone, `{ "zone": "alerts" }`;
- a widget, `{ "widget": "brand" }` (strip items only);
- a container, `{ "direction": "stacked", "gap": 4, "padding": 8, "items": [ ... ] }`, up to a few
  levels deep;
- a grid, `{ "columns": 2, "rows": 2, "items": [ ... ] }`, whose items may also have `col`, `row`,
  `colSpan` and `rowSpan` (items without `col` and `row` fill the free cells in order).

Every zone appears exactly once. Any item can have:

| Field | Meaning |
|---|---|
| `width`, `height` | A number is a fixed size in pixels; `"fill"` (the default) shares what is left; `{ "fill": 2 }` takes two shares. Width is always across and height always down, whatever the direction |
| `margin` | Space kept clear around the item: a number, or `{ "left", "right", "top", "bottom" }` |
| `align` | `start`, `center` or `end`, for an item smaller than its place |

A strip that holds no zone while the layout has zones is laid out by hand: each zone has its own `x`,
`y`, `width` and `height`.

## Appearance

`typography` sets the font family and the size, weight and style for the `brand`, `badge`, `clock`
and `carousel` (content) roles. `effects.regions` gives a zone, by `id`, a `background`, an `overlay`
on top of its content, a `shadow` at one side and a `fade`. A fade thins the content out to nothing
toward an edge and leaves the background alone: `{ "enabled": true, "side": "right", "width": 96 }`,
where `side` is `left`, `right` or `both` (those values are the defaults when the block is there).
Content never comes to rest inside a fade: it rests a fade's width in from each faded edge (or the
widget's gap, fade or shadow, whichever reaches farther), and a ticker slide that no longer fits
between them scrolls.
Under `brand` and `clock`, `fade` (`enabled`, `width`; no side) thins the content beside the widget
toward it, and `shadow` darkens it; each is off unless the layout sets it. Their `background` is the
widget's own panel (the brand uses `colors.json` `brand.background` when it has none; the clock has
no panel then and the strip shows behind it), and it can fade out at its edges into the strip:
`{ "enabled": true, "gradient": "#0050FF", "fade": { "edge": "right", "width": 24 } }`, where `edge`
is `left`, `right` or `both` and `width` is in pixels inside the widget. The text and logo stay
whole. Without `fade` the background has no edge fade. Adding the brand in the
editor gives it the shipped shadow (12 px), and adding the clock the shipped fade (96 px) and overlay;
switch them off in their cards. `animation_overrides` changes `scroll_speed`, `scroll_delay`, `hold`
and `transition` per role. Colors use the same notation as [content](content.md#colors).

The editor writes only what matters: a widget that is not on the strip has no entry under `brand` or
`clock`, and a `shadow` or `fade` that is off and otherwise at its defaults is left out (one that is
off but has its own width, side or strength is kept, so switching it back on brings those back).
Deleting an item in the editor leaves nothing of it in the file: a zone takes its `effects.regions`
entry and its `animation_overrides` with it (its slides in `content.gzl` stay, since another layout
may use the same role), a container takes everything in it, and a widget takes its settings and
effects (the logo file itself is never deleted). Clear strip removes every item and keeps the strip's
size and direction. In the editor a container's `direction` is shown as Across or Stacked and can be
flipped at any time.

Every item's Size card in the editor sets `width` and `height`, each Fixed (a number) or Fill; a Fill
item's Share is the `n` of `{ "fill": n }`. Nothing can be made smaller than 24 px: a smaller typed
value is set to 24, and one that would leave another item under 24 stops at the most it can be. The
card says which happened. A file that already holds a size under 24 is laid out as written, and the
editor's status line names it. When every item along a container is Fixed and the container is
bigger, the card and the left list say how many pixels are free; Fill, or "Make last item Fill" on the
container's card, takes them up.

## Current limits

- The brand's and the clock's width is always a number (Fixed); their height can be Fixed or Fill.
- The brand and the clock sit only at the start or the end of the strip's items, not between zones
  or inside a group. A layout that puts one elsewhere doesn't load, and says so: "The clock is in the
  middle of the strip. For now the brand and the clock can only sit at the start or the end of the
  strip."
