// ────────────────────────────────────────────────────────────────────────────
// Glazeline — glass style surface painters (editor redesign).
//
// Three painters for the redesign's surfaces. Each takes a rect the layout engine already
// resolved and a recipe from the theme (editor_theme.h); none of them decides geometry.
//
//   Editor_DrawShadow — one soft drop shadow under a rounded rect.
//   Editor_DrawGlow   — the same softness in a color, with no offset.
//   Editor_DrawInnerLine — the 1 px inside-top light / inside-bottom shade on its own.
//   Editor_DrawGlass  — panel, card, pill, chosen segment, selected row, white active pill:
//                       drop shadows, vertical fill, inner top light, inner bottom shade,
//                       hairline edge, in that order.
//   Editor_DrawWell   — text field, segmented control, code box, slider track: bottom outer
//                       light, fill, inner top shadow, dark inner edge, hairline edge.
//
// `fade` (0..1) multiplies every alpha, for surfaces that fade in and out. Gradient brushes
// come from the render context's cache (MakeAlphaRampBrush) and take the fade as brush
// opacity, so a fade does not create new brushes.
//
// Shadows and glows are one smooth Gaussian blur of the shape (no stacked rings), with a
// standard deviation of blur / 2.7, so each fades to nothing at its blur setting. The blurred
// shape is made once, as an 8-bit alpha mask, and kept per device in a small cache: a shape
// at least its "core" size (its corner radius plus the blur's reach, twice, on an axis) is
// kept at that core size and its middle stretched when drawn, so moving or resizing a panel
// reuses its mask. Color and strength come from the brush at draw time, so a fade or a color
// change never makes a new mask. Editor_Surface_ReleaseDeviceResources drops the cache.
//
// Glass fills fade from their top color to their bottom color over the top
// EditorSpacing::s64 px and stay flat below (a shorter surface fades over its full height).
//
// Known difference from the mockups: a CSS box shadow is never drawn under its own box; here
// the shadow is drawn first and the box painted over it. On the editor's black background
// the two look the same, because the glass fills are nearly black already. A translucent
// surface over bright content (such as the quick bar over the strip) reads a little darker.
//
// Editor chrome only. The broadcast renderer never calls these.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>

#include "editor_design_system.h"   // EditorShadow, EditorRadius, Editor_PillRadius
#include "editor_theme.h"           // EditorGlassRecipe, EditorWellRecipe

// within (optional, here and on Editor_DrawGlow): the caller's clip, or a rect holding it;
// parts of the blurred shape wholly outside it are not drawn. Same pixels either way.
void Editor_DrawShadow(const D2D1_RECT_F& rect, float radius,
                       const EditorShadow& shadow, float fade,
                       const D2D1_RECT_F* within = nullptr);

// A colored glow around a rounded rect (no offset): the slider fill's faint light, the
// selected zone's glow. color.a is the glow's strength.
void Editor_DrawGlow(const D2D1_RECT_F& rect, float radius,
                     D2D1_COLOR_F color, float blur, float fade,
                     const D2D1_RECT_F* within = nullptr);

// The glass recipe's 1 px line just inside the edge, on its own: along the top (a light)
// or the bottom (a shade). For surfaces that fill themselves, such as a slider fill.
void Editor_DrawInnerLine(const D2D1_RECT_F& rect, float radius,
                          D2D1_COLOR_F color, float fade, bool atTop);

void Editor_DrawGlass(const D2D1_RECT_F& rect, float radius,
                      const EditorGlassRecipe& recipe, float fade);

// Glass over an opaque base, for panels that float over content (popups, modal, pickers,
// tooltips). The mockups' glass always sits on black; over the canvas or the inspector a
// 6 % wash would let the content read through, so the base (theme.chromeWindowBg) goes
// down first. Shadows, base, then the glass recipe without its shadows.
void Editor_DrawFloatingGlass(const D2D1_RECT_F& rect, float radius,
                              const EditorGlassRecipe& recipe, D2D1_COLOR_F base, float fade);

void Editor_DrawWell(const D2D1_RECT_F& rect, float radius,
                     const EditorWellRecipe& recipe, float fade);

// Every pixel Editor_DrawGlass or Editor_DrawFloatingGlass can touch for this rect and
// recipe: the rect and its drop shadows. For a caller that redraws only part of the window
// and skips a surface that cannot reach it.
D2D1_RECT_F Editor_GlassBounds(const D2D1_RECT_F& rect, const EditorGlassRecipe& recipe);
// The same without the drop shadows: the fill, inner lines and edge only.
D2D1_RECT_F Editor_GlassBodyBounds(const D2D1_RECT_F& rect);

// Only the drop shadows of Editor_DrawFloatingGlass, drawn exactly as it draws them. For a
// partial redraw that reaches a floating surface's shadow but not the surface itself.
void Editor_FloatingGlassShadows(const D2D1_RECT_F& rect, float radius,
                                 const EditorGlassRecipe& recipe, float fade,
                                 const D2D1_RECT_F* within = nullptr);

// Drops every cached shadow and glow mask, on every device. Called when the main render
// target is released (Editor_Chrome_ReleaseDeviceResources).
void Editor_Surface_ReleaseDeviceResources();

// Drops the masks made for `rt`'s device. A peer render target (the native popup and
// picker windows) calls this before it releases its target.
void Editor_Surface_ReleaseDeviceResourcesFor(ID2D1RenderTarget* rt);
