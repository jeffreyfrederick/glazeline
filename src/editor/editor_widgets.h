// ────────────────────────────────────────────────────────────────────────────
// Glazeline — widgets: the brand and the clock as items of their own, beside zones.
//
// One small table describes each widget (name, tag text, default end, quick bar pills, how
// it is shown and hidden). Only Brand and Clock exist. The table is shaped so more widgets
// could be added later; there is no general "add widget" system.
//
// "Not on the strip" is no item for it in the strip; deleting a widget removes its item, its
// settings and its effects, and leaves the logo file alone. A widget off the strip has no
// settings in the saved file (SerializeProfileToFile).
// UI thread only.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <windows.h>

#include "../scene_types.h"

enum class WidgetKind { Brand, Clock };
enum class EditorChromeSel;   // editor_input.h: the canvas selection of a widget

// What a widget's quick bar pill does.
enum class WidgetAction { ReplaceLogo, EditText, Colors, Format, Shadow };

struct WidgetPill {
    const wchar_t* label;
    const char*    labelU8;   // for Clay's measure
    WidgetAction   action;
    bool           primary;   // the white pill (the first action, as in the mockups)
};

struct WidgetInfo {
    WidgetKind         kind;
    const wchar_t*     name;        // on screen: the list row, the Add button
    const char*        nameU8;
    const wchar_t*     tag;         // the canvas tag: "Brand · widget"
    const wchar_t*     traceKey;    // test traces: "brand"
    WidgetSide         defaultEnd;  // the end it sits on when the layout names none
    const WidgetPill*  pills;       // quick bar, in order
    int                pillCount;
    StripWidget        item;        // its item in the strip; no item = off the strip
};

constexpr int kWidgetCount = 2;

// Every widget, in list order.
const WidgetInfo& Editor_Widget_Info(WidgetKind w);
const WidgetInfo& Editor_Widget_InfoAt(int i);   // 0 .. kWidgetCount-1

// Canvas selection <-> widget.
EditorChromeSel Editor_Widget_Sel(WidgetKind w);
bool            Editor_Widget_FromSel(EditorChromeSel s, WidgetKind* out);

// Moves the widget's strip item (when it has one) to the end its side names
// (brandChrome.side / clockChrome.side), the brand outermost when both share an end.
void Editor_Widget_MoveToSide(DisplayProfile& p, StripWidget w);

// True when the widget is on the strip (the strip has its item).
bool Editor_Widget_IsOnStrip(const DisplayProfile& p, WidgetKind w);

// Take the widget off the strip with its settings and effects: one undo step; Undo brings it
// all back and selects it again. Never deletes a file.
void Editor_Widget_Delete(HWND hwnd, WidgetKind w);

// Drops the widget's settings (keeping the end it sits on) and its effects.regions entries
// and transition, unless a zone files effects under the same name. No undo step of its own.
void Editor_Widget_Forget(DisplayProfile& p, WidgetKind w);

// Put the widget back on the strip: one undo step; selects it. A widget with no effect keys
// of its own gets the shipped look (brand shadow; clock fade and overlay) as real keys. When
// the strip has to change for it (stacked, or padded, with no widget), that is part of the
// same step and Editor_Widget_StripNote says so.
void Editor_Widget_Add(HWND hwnd, WidgetKind w);

// The status line's note after an Add that changed the strip ("The strip now runs across so
// the clock can sit at its end."), until the layout's history next changes; else nullptr.
const wchar_t* Editor_Widget_StripNote(const DisplayProfile& p);
// Put a note about the strip on the status line, until the layout's history next changes
// (a refused edit says why).
void Editor_Widget_SetStripNote(const DisplayProfile& p, const wchar_t* text);

// Run a quick bar pill's action for the widget (selects it first when needed).
void Editor_Widget_RunAction(HWND hwnd, WidgetKind w, WidgetAction a);
