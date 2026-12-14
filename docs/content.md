# Content

`assets/content.scl` holds what the strip shows. It is a small markup format with a fixed set of
tags. Save the file and the strip updates; mistakes are listed in `assets/content.scl.log`, and the
first one also appears in the right-click menu and the editor's status bar.

## Structure

```
zone → group → slide → text, badge, asset, variable, line, space
```

- A **zone** is matched to the zones of the current layout: its `id` is compared with their `role`.
  Several zones of a layout can show the same content.
- A **group** is a set of slides. A zone plays all slides of one group, then moves to the next group.
- A **slide** is one screenful. `mode="static"` places it once, aligned as the layout says.
  `mode="ticker"` scrolls it when it is wider than the zone, and always lets it finish.

## Tags

| Tag | Attributes | Notes |
|---|---|---|
| `<text>` | `color`, text style, effect | The text goes between the tags |
| `<badge>` | `type`, `background` | `type` is a style from `assets/colors.json` |
| `<asset>` | `src`, `width`, `height`, `margin-left`, `margin-right` | SVG or bitmap from `assets/images` or `assets/icons` |
| `<variable>` | `token`, text style | Shows a value from `assets/values.scl` |
| `<line>` | `color`, text style, effect | Joins its children without gaps, e.g. for one differently colored word |
| `<space>` | `width` | Extra room, in pixels |

**Text style:** `weight` (`thin` to `black`), `italic` (`italic` or `normal`), `size` in pixels,
`family`, `underline` and `strike` (`on` or `off`). Anything left out comes from the layout.

**Effect:** `effect="breathing"` fades the text in and out. Tune it with `speed` in seconds,
`min-alpha` and `max-alpha`.

## Colors

Colors are written as `#RRGGBB`, `#RRGGBBAA`, a name from `text_colors` in `assets/colors.json`
(for example `success`), or a gradient:

```
linear(90,#60A5FA 0%,#F472B6 100%)
```

The first number is the angle: 90 runs left to right, 180 top to bottom.

## Live values

`assets/values.scl` contains nothing but values:

```xml
<variable token="weather.temperature">22°C</variable>
```

Rewrite it from any script and every `<variable token="weather.temperature"/>` follows. A token
without a value shows as `@weather.temperature`.

```powershell
"<variable token=`"build.status`">passing</variable>" | Set-Content assets\values.scl -Encoding utf8
```
