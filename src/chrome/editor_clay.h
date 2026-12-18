// ────────────────────────────────────────────────────────────────────────────
// Glazeline — Clay adapter for editor chrome layout.
//
// Clay (src/third_party/clay.h, v0.14) is used here strictly as a LAYOUT CALCULATOR, never
// as a renderer. The editor draws its own rich visuals (field gradient / shine /
// focus-pulse, halos) that Clay's solid-color rectangle commands can't reproduce — so we
// ignore Clay's render-command stream entirely. Instead we:
//
//   1. Editor_Clay_Begin(outer)         — open a layout pass against a D2D rect
//   2. CLAY({...}) { ... } / CLAY_TEXT  — declare the element tree (Clay macros)
//   3. Editor_Clay_End()                — finalize (Clay_EndLayout)
//   4. Editor_Clay_RectById("name")     — read each element's computed rect
//
// This is the exact role the bespoke Chrome_WalkStack engine plays today (publish rects by
// name; surfaces draw their own visuals; render AND hit-test consume the SAME rects).
// Editor_Clay_RectById is the cognate of Chrome_RectByName — LOUD on miss, same as A1.
//
// NON-GOALS (kept from the chrome runtime ethos):
//   • No Clay rendering / theming. Clay publishes geometry; surfaces paint.
//   • No retained Clay scene. The tree is rebuilt per pass (Clay is cheap).
//   • Not in the broadcast render path. Editor surfaces only.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d2d1.h>

#include "../third_party/clay.h"  // declarations only (CLAY_IMPLEMENTATION lives in editor_clay.cpp)

// ─── Editor font IDs ────────────────────────────────────────────────────────
// Passed as Clay_TextElementConfig.fontId (via CLAY_TEXT). The measure callback
// maps each to a pre-built editor IDWriteTextFormat* (size baked into the
// format — Clay's fontSize is currently ignored, matching the editor's
// fixed-format model). Add a case in Editor_Clay_FormatForFont when minting a
// new editor text role.
enum EditorClayFont : uint16_t {
    EC_FONT_MODAL_TITLE = 0,  // g_fmtModalTitle    (Bold 13)
    EC_FONT_MODAL_BODY,       // g_fmtInspectorVal  (Regular 13)
    EC_FONT_PILL,             // g_fmtPillCenter    (pill / chip centered)
    EC_FONT_INSPECTOR_VAL,    // g_fmtInspectorVal  (Regular 13)
    EC_FONT_SECTION_LABEL,    // g_fmtInspectorHeader (SemiBold 11, small spaced capitals)
    EC_FONT__COUNT
};

// One-time init: allocates Clay's arena, registers the DirectWrite measure
// callback + an error handler. Idempotent — safe to call before every pass;
// the first call wins, the rest are no-ops. Must be called after DirectWrite
// (g_dw) and the editor text formats are initialized.
void Editor_Clay_Init();

// Open a layout pass against an outer D2D rect. The outer rect's top-left
// becomes the layout origin, so rects returned by Editor_Clay_RectById are in
// the SAME (window) coordinate space as `outer`. Calls Editor_Clay_Init()
// internally, so callers don't have to.
void Editor_Clay_Begin(const D2D1_RECT_F& outer);

// Finalize the layout pass (Clay_EndLayout). The returned render-command array
// is intentionally discarded — geometry is read back via Editor_Clay_RectById.
void Editor_Clay_End();

// Read a computed element rect by its CLAY_ID string, in window space (origin
// offset from Editor_Clay_Begin already applied). LOUD on miss, per A1:
//   DEBUG   — OutputDebugStringW the bad id, then __debugbreak().
//   RELEASE — zero-area sentinel rect (a zero-pixel draw is visibly wrong,
//             not a silent transparent no-op).
D2D1_RECT_F Editor_Clay_RectById(const char* id);
// Same, for an element declared with CLAY_IDI(id, index).
D2D1_RECT_F Editor_Clay_RectByIdIndex(const char* id, uint32_t index);

// Non-owning Clay_String from a runtime/static C string. The char* is NOT
// copied — it must outlive the layout pass (EndLayout). Use for dynamic
// CLAY_TEXT content and dynamic ids (CLAY_ID requires a string literal; for
// runtime strings build the id from Clay_GetElementId(Editor_Clay_Str(...))).
Clay_String Editor_Clay_Str(const char* s);
