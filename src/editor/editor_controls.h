// ────────────────────────────────────────────────────────────────────────────
// Glazeline — glass style controls (editor redesign): knob, switch, slider, segmented.
//
// Paint only. Every function takes rects the caller already has from the layout engine and
// a theme; none of them owns state, hit testing or animation. Callers keep their own
// hover / on / value animation and pass the eased values in, the same split as the pill
// primitive (editor_pill.h).
//
// Sizes come from EditorSize (switch, slider, knob, segment), colors from the theme's glass
// fields, depth from EditorDepth. Surfaces come from editor_surface.h.
//
// Editor chrome only. The broadcast renderer never calls these.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>

#include "editor_theme.h"

// Round knob lit from the upper left: drop shadow, light-to-dark fill, a soft highlight
// toward the upper left, and a dark hairline rim. Used by the slider and the switch, and
// meant for gradient stop handles and canvas handles later.
void Editor_DrawKnob(D2D1_POINT_2F center, float diameter,
                     D2D1_COLOR_F light, D2D1_COLOR_F dark,
                     const EditorShadow& shadow, float fade, const EditorTheme& th);

// On/off switch filling `rect` (EditorSize::switchWidth x switchHeight). onT runs 0 (off:
// a well with a grey knob on the left) to 1 (on: the accent track with a white knob on the
// right); values between cross-fade the track and slide the knob.
void Editor_DrawSwitch(const D2D1_RECT_F& rect, float onT, float fade, const EditorTheme& th);

// Horizontal slider. `rect` is the control's row (EditorSize::sliderKnob tall); the track
// runs its full width, centered. value01 places the knob, whose center stays inside the
// rect, so 0 and 1 sit flush with the track's ends. The accent fill runs from the left end
// to the knob, its gradient spanning the whole track (so the color under the knob shows
// where along the range the value is).
void Editor_DrawSlider(const D2D1_RECT_F& rect, float value01, float fade, const EditorTheme& th);

// Center x of the slider knob for value01 in `rect`, and the inverse; callers use these for
// hit testing and dragging so the knob and the pointer agree.
float Editor_SliderKnobX(const D2D1_RECT_F& rect, float value01);
float Editor_SliderValueAt(const D2D1_RECT_F& rect, float x);

// Segmented control: one well around the whole row, then one pill per choice inside it.
// The chosen pill is raised glass; others are bare and pick up a faint pill on hover.
void Editor_DrawSegmentWell(const D2D1_RECT_F& rect, float fade, const EditorTheme& th);
void Editor_DrawSegment(const D2D1_RECT_F& rect, bool chosen, float hoverT, float fade,
                        const EditorTheme& th);
D2D1_COLOR_F Editor_SegmentLabelColor(bool chosen, float hoverT, float fade,
                                      const EditorTheme& th);
