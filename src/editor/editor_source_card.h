// ────────────────────────────────────────────────────────────────────────────
// Glazeline — the inspector's source card painter.
//
// Draws a block of JSON (SerializeZoneSource's output) or of content markup in Geist Mono (g_fmtCodeMono),
// wrapped to a width, with quiet syntax colors from the editor theme:
//   { } [ ] : ,          codePunctuation
//   keys (with quotes)   chromeTextCode
//   other strings        codeString
//   numbers              codeNumber
//   true / false / null  codeLiteral
//   anything else        chromeTextCode
//
// A line too long for the width is soft-wrapped for display only (the text is never
// changed): each continuation starts at the line's indent plus 4 columns, broken after a
// comma or space where possible, never inside a word like "#RRGGBB" unless it can't fit.
// Measure and Draw use the same wrapped layout, so heights always agree.
//
// One text layout is kept, keyed by (text, width, format), so an unchanged card costs
// nothing to redraw. Brushes are made once per render target and faded with SetOpacity.
// Trailing line breaks in the text are ignored. UI thread only.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <string>

#include <d2d1.h>

struct EditorTheme;

// Which colors to apply. Markup (content.gzl) uses the same theme colors:
//   < > / =              codePunctuation
//   tag and attribute names, text between tags   chromeTextCode
//   attribute values (with quotes)                codeString
enum class CodeLanguage { Json, Markup };

// Height of the text wrapped at `width` (DIPs). 0 for empty text or no format.
float Editor_SourceCode_Measure(const std::wstring& text, float width,
                                CodeLanguage lang = CodeLanguage::Json);

// Draw the text with its top-left at `origin`, wrapped at `width`. `fade` (0..1) scales
// every color's opacity. Draws on g_rt; call between BeginDraw and EndDraw.
void  Editor_SourceCode_Draw(const std::wstring& text, D2D1_POINT_2F origin, float width,
                             float fade, const EditorTheme& th,
                             CodeLanguage lang = CodeLanguage::Json);

// Drop the cached layout and brushes. Call wherever the render target is released.
void  Editor_SourceCode_ReleaseDeviceResources();
