// ────────────────────────────────────────────────────────────────────────────
// Glazeline — authoring-layer parser cluster.
//
// extracted from main.cpp. Sibling to src/config/config_parse.{h,cpp} — config_parse owns
// config.json / colors.json / settings.json parsing; this TU owns content.gzl markup
// parsing AND content.json content parsing. Both content formats land here because the JSON
// content parser (ParseJElement / ParseCarousels) and the markup compiler (MCompile*) share
// renderer-contract resolution rules (per-element keep verdicts, color/effect resolution,
// asset src sanitization, breathing-effect clamps) — splitting them would risk drift
// between the two surface forms.
//
// Header surface: exactly one symbol — ParseZones, the consumer entry point. Every M*
// parser primitive, every MCompile* per-tag compiler, MParseMarkup, CompileGzlToZones,
// ParseJElement, ParseCarousels, and ParseGzlZones are file-local in markup_compile.cpp.
// ParseJElement + ParseCarousels are NOT exposed — their only callers are inside this TU
// (ParseCarousels is called from ParseZones; ParseJElement is called from ParseCarousels
// and itself recursively). External consumers (BuildContentSnapshot in main.cpp; the
// content-worker publish path in WinMain) reach the cluster exclusively through ParseZones.
//
// Cross-TU reads land on already-published surfaces:
//   • JGetVal / JArrayElems / JLoadF / JLoadB / ParseHexColor / ParseColorSpec via
//     config/config_parse.h
//   • g_textColors via the extern in config/config_parse.h
//   • g_cfg.animation.breathing.* via the extern in app_config.h
//   • g_contentPath via a local extern in markup_compile.cpp (matches precedent in
//     render_layout.cpp — main.cpp defines the symbol non-static, consumer TUs reach it via
//     local extern rather than promoting a single string global to a header)
//   • g_badgeStyles is NOT read from this TU — it threads through every entry point as a
//     const& parameter
//
// JSON/markup parity preservation. The two surface forms must produce identical
// Element/Slide/CarouselGroup/Zone trees from semantically equivalent input. Parity is
// preserved by construction because both paths:
//   • Share the same color/effect resolution surface (ParseHexColor / ParseColorSpec /
//     g_textColors / g_cfg.animation.breathing.*)
//   • Apply identical per-element 'keep' verdicts inline (JSON path) vs as MCompile* bool
//     returns (markup path) — text drops on empty content; badge always kept (legacy);
//     asset requires src + width > 0; inline requires non-empty children
//   • Apply identical container 'non-empty' filters (empty group/zone drops in
//     ParseCarousels; same drops via the MCompile* bool returns in markup)
//   • Sanitize asset src to basename (strip path components)
//   • Clamp breathing min/max alpha at parse time
//   • Are downstream of BuildContentSnapshot's strict-empty filter which stays in main.cpp
//
// lifted from main.cpp (anchor: pre-slice line numbers from the 12a-shipped baseline):
//   • Content parser (JSON path):
//     - ParseJElement                              (formerly :508-606)
//     - ParseCarousels                             (formerly :611-642)
//   • Markup AST types:
//     - MarkupAttr / MarkupNode / MarkupDiag / MarkupCursor
//       (formerly :677-707)
//   • Markup parser primitives:
//     - MEmitDiag / MPeek / MMatch / MAdvance / MSkipWS / MSkipWSAndComments / MIsNameStart
//       / MIsNameChar / MReadName / MExpandEntity / MReadQuotedValue / MIsTextBearingTag /
//       MParseTextContent / MParseElement / MParseChildren / MParseMarkup
//       (formerly :709-1095)
//   • Markup compiler:
//     - MFindAttr / MTryFloat / MValidateAllowedAttrs / MApplyEffectAttrs
//       (formerly :1108-1170)
//     - MCompileText / MCompileBadge / MCompileAsset / MCompileLine / MCompileSlide /
//       MCompileGroup / MCompileZone / CompileGzlToZones           (formerly :1172-1383)
//     - MReportDiags                               (formerly :1402-1453)
//   • Entry points:
//     - ParseGzlZones                              (formerly :1469-1500)
//     - ParseZones (the published one)             (formerly :1515-1594)
//
// Audit-pattern catch (per the slice 12b audit, MParseMarkup + CompileGzlToZones were not
// named explicitly in the plan's "M* / MCompile*" shorthand but are exclusively called
// inside the cluster (ParseGzlZones is their only caller). They move with the cluster as
// file-local helpers, matching the 9a-12a audit discipline of always extending the symbol
// list one callee level deeper than the plan named.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <map>
#include <string>
#include <vector>

#include "../scene_types.h"   // BadgeStyle, Zone

// Parse a content source (content.gzl or content.json) into a vector of
// Zone shapes. Detection is by first non-whitespace character:
//   • '<' or .gzl extension → markup pipeline (ParseGzlZones)
//   • '{' → modern JSON ({ "zones": [...] })
//   • '[' → legacy JSON (root array of carousels; auto-wrapped into a
//           single implicit "main" zone)
//
// Returns an empty vector if the file cannot be opened, if the source
// is empty / whitespace-only, or if every parse path produces zero
// zones. Diagnostics for markup sources are surfaced via the side log
// at <path>.log AND OutputDebugStringW (capped at 20 per parse).
//
// Called from BuildContentSnapshot in main.cpp AND from the worker-
// publish path in WinMain.
// What is wrong with the content right now, in words for the author, or empty.
// Set by each parse; a missing image is noted when it is loaded. Thread-safe.
std::wstring ContentProblem();
void         ContentProblem_NoteMissingImage(const std::wstring& basename);

std::vector<Zone> ParseZones(const wchar_t* path,
                             const std::map<std::wstring, BadgeStyle>& styles);

// Top-level structure is syntactically a sibling of content.gzl (same markup primitives),
// but the closed tag set is exactly one element kind: `<variable
// token="...">value</variable>`. Returns a token → value map; empty on file-missing,
// parse-failure, or a well-formed source with zero <variable> elements (which is the
// expected startup-shipping state for a fresh values.gzl). Diagnostics surface via a
// sibling side log at <path>.log AND OutputDebugStringW, matching the content-side
// reporting channel exactly.
//
// Called from ParseValuesGzl's synchronous seed in WinMain (before the first
// ApplyFullLayoutPipeline) AND from the values-worker publish path.
std::map<std::wstring, std::wstring> ParseValuesGzl(const wchar_t* path);
