# Layouts

Each file in `assets/profiles` is one layout. It says how big the strip is, which zones it has, where
they go and how they look. The editor (F3) writes these files; you can also edit them by hand and
restart. `_template.json` supplies defaults and is not a layout itself.

```json
{
  "name": "Ticker with Alerts",
  "container_width": 1280,
  "container_height": 48,
  "chrome": { "brand": { "visible": false } },
  "zones": [
    { "role": "alerts", "id": "alerts", "layout_mode": "static", "align": "center" },
    { "role": "headlines", "id": "headlines" }
  ],
  "profile_layout": {
    "type": "row",
    "children": [
      { "zone": "alerts", "row_width": 240 },
      { "zone": "headlines", "flex": 1 }
    ]
  }
}
```

## Strip

| Field | Meaning |
|---|---|
| `container_width`, `container_height` | Size in pixels; `0` uses `runtime_window` from `assets/config.json` |
| `brand.width`, `clock.width` | Width of the brand panel and the clock |
| `chrome.brand.visible`, `chrome.clock.visible` | `false` hides the brand panel or the clock |
| `brand_chrome.image.path` | Logo for the brand panel, e.g. `assets/images/logo.svg` |

## Zones

| Field | Meaning |
|---|---|
| `id` | Unique name, used by `profile_layout` |
| `role` | Which content the zone shows: the zone `id` in `content.scl` |
| `layout_mode` | `ticker` (default) or `static` |
| `align` | `left`, `center` or `right`, for slides that fit |
| `font_size`, `scroll_speed` | Override the defaults for this zone |
| `sync_group` | Zones with the same value change slides together |

## Placement

`profile_layout` is a container of `type` `row`, `column` or `grid`, with optional `gap` and
`padding` in pixels. Each child is either a `zone` or another container under `layout`, up to a few
levels deep. Every zone appears exactly once.

| Inside a | Fixed size | Share of the rest | Other |
|---|---|---|---|
| `row` | `row_width` | `flex` | `row_height`, `align` |
| `column` | `column_height` | `flex` | `column_width`, `align` |
| `grid` | `cell_width`, `cell_height` | | `col`, `row`, `colSpan`, `rowSpan` |

A grid also needs `columns` and `rows`. Children without `col` and `row` fill the free cells in order.

## Appearance

`typography` sets the font family and the size, weight and style for the `brand`, `badge`, `clock`
and `carousel` (content) roles. `effects.regions` gives a zone, by `id`, a `background`, an `overlay`
on top of its content and a `shadow` at one side. `animation_overrides` changes `scroll_speed`,
`scroll_delay`, `hold` and `transition` per role. Colors use the same notation as
[content](content.md#colors).
