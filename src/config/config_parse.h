// ────────────────────────────────────────────────────────────────────────────
// Glazeline — config parser + profile validation cluster.
//
// extracted from main.cpp. The config-cluster home that 10a explicitly pre-flagged ("a
// future config-cluster slice may move the LoadAppConfig parser + JLoad / Load* helpers").
// Three concerns, one cluster, one TU:
//
//   1. JSON primitives (J* / JLoad*) and color/style parse helpers. Consumed by
//      LoadAppConfig + LoadColors + LoadUserSettings inside this TU, and by main.cpp's
//      still-resident content parser (ParseJElement / ParseCarousels / ParseZones — slated
//      for 12b). Published here so 12b's markup_compile.cpp picks them up by the same
//      include when it lands.
//
//   2. Top-level entry points — LoadAppConfig / LoadUserSettings / SaveUserSettings /
//      LoadColors / EmitAllProfilesValidationReport / DumpAllProfilesToDir. main.cpp's
//      WinMain + InitD2D + Editor_DispatchMenuCmd reach these by name; nothing else.
//
//   3. Color globals owned by LoadColors. Five ColorSpec / palette globals that LoadColors
//      initializes from colors.json — g_brandBg / g_brandText / g_clockText / g_colText /
//      g_textColors. Definitions stay in main.cpp (next to the surviving content-parser
//      reads); the `static` qualifier drops on each so config_parse.cpp can write them
//      across the TU boundary. Same pattern as 9d's g_colBg / g_clockBg drop (definition
//      shared with consumer; writer-TU reaches via extern).
//
// Profile validation lives in the same TU because every step in the validation chain —
// ClassifyLayout, LayoutTypeStr, LayoutErrorFixHint, ExtractErrorZoneId, the report
// writers, the dump-mode writer — reads g_cfg.profiles[] and produces DisplayProfile-shaped
// output. Tightly coupled to LoadAppConfig's output shape; splitting creates an artificial
// boundary. Editor profile enumeration accessors (Editor_ActiveProfileMut /
// Editor_ProfileCount / Editor_ProfileName) migrate alongside this slice but land in
// editor_input.{h,cpp} — they bridge editor input handling to g_cfg.profiles[], not the
// parser body.
//
// LayoutTypeStr / LayoutErrorFixHint / ExtractErrorZoneId have external linkage (consumed
// by editor_overlay.cpp through forward decls in editor_overlay.h — pattern). After 12a
// their bodies live here; the forward decls in editor_overlay.h stay valid (compatible
// signatures). No duplicate decl in this header.
//
// InitPerfFromEnv (main.cpp) STAYS in main.cpp — small-function app-state glue, writes g_fp
// (frame_perf.cpp), not g_cfg.
//
// lifted from main.cpp:
//   • JSkipWS / JReadStr / JMatchClose / JGetVal / JArrayElems / JObjectEntries
//     (formerly :565-705)
//   • JLoadF / JLoadI / JLoadB / JLoadS (formerly :710-722)
//   • ParseHexColor / ParseColorSpec    (formerly :430-509)
//   • ParseAlignment / ParseFontWeight / ParseFontStyle  (formerly :723-744; file-local in
//     cpp)
//   • 14 Load* config field loaders     (formerly :745-917; file-local in cpp)
//   • EmitLayoutError / ParseLayoutNode / ValidateGridPlacements / CollectAndValidateLeaves
//     / ParseProfileLayout   (formerly :942-1339; file-local)
//   • LoadAppConfig                      (formerly :1341-1481)
//   • SanitizeProfileNameForFile / LayoutTypeStr / FmtFloat3 / ClassifyLayout /
//     LayoutStatusStr / LayoutErrorFixHint / ExtractErrorZoneId / LayoutTreeSummary /
//     WalkLayoutTreeSummary / SummarizeLayoutTree / WriteValidationReportBlock /
//     DumpProfileToStream / DumpAllProfilesToDir / EmitProfileValidationReport /
//     EmitAllProfilesValidationReport (formerly :1539-1996)
//   • UserSettings + sub-structs (WinPos / WinSize / WindowSettings) (formerly :134-148;
//     types published here)
//
// Static drops on globals that LoadColors writes (definitions stay in main.cpp):
//   • g_brandBg / g_brandText / g_clockText / g_colText (formerly main.cpp — `static`
//     dropped)
//   • g_textColors                        (formerly main.cpp — `static` dropped)
//
// Editor accessor relocation (same slice; lands in editor_input.{h,cpp}):
//   • Editor_ActiveProfileMut / Editor_ProfileCount / Editor_ProfileName (formerly
//     :1962-1976; decls already in editor_input.h, bodies move to editor_input.cpp)
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <d2d1.h>
#include <dwrite.h>

#include "../app_config.h"     // AppConfig, ColorSpec via scene_types.h, every config sub-type
#include "../scene_types.h"    // BadgeStyle, ColorSpec, DisplayProfile, LayoutType, ProfileLayout

// ─── User settings model ──────────────────────────────────────────────────
// settings.json captures app-controlled state that persists across runs.
// Layered with config.json: config supplies defaults, settings overrides at runtime.
struct WinPos  { int x = 0, y = 0; };
struct WinSize { int width = 0; int height = 0; };  // used by EditorViewportSettings

// Window user-state. Artboard dimensions are NOT here — they're per-profile
// (DisplayProfile.containerWidth / containerHeight) with the runtime_window
// inherit-default in config.json. This struct holds non-artboard window
// state only: the runtime window's last position + toggles (always-on-top,
// snap). Editor-viewport position/size lives in EditorSettings::viewport.
struct WindowSettings {
    WinPos  position;
    bool    alwaysOnTop = false;
    bool    snapEnabled = true;
};

// Editor viewport user-state. "Where the editor workspace window was last." Independent of
// the artboard (artboard dims live per-profile via DisplayProfile.containerWidth /
// containerHeight; this struct is the workspace HWND around the artboard).
//
// Position + size are written by editor-mode WM_EXITSIZEMOVE + WM_NCLBUTTONDBLCLK (the
// gesture that pre-Slice-6 wrote window.{position, size}). Position is read by
// Editor_ApplyWindowPositionOnEnter on the Runtime→LayoutEdit edge (one-shot, sibling of
// Editor_ApplyWindowSize so the mid-session SWP_NOMOVE callers stay untouched), then
// clamped to the nearest monitor's work area so a stale value can't strand the window.
// First-launch sentinel: skip the apply when no editor session has ever persisted a size,
// so the first F3-enter doesn't teleport to (0,0).
//
// Size IS read by Editor_ApplyWindowSize in editor mode: HWND target =
// max(EffectiveClientWidth/Height(), editor.viewport.size.*). Zero on first F3 enter
// (default-constructed struct) → max degrades to the tight-wrap floor (artboard + chrome
// reserves). User-grown editor sizes round-trip across F3 cycles and app launches.
struct EditorViewportSettings {
    WinPos  position;
    WinSize size;
};

struct EditorSettings {
    EditorViewportSettings viewport;
};

// Dock window user-state. Captures the editor dock's geometry across app launches: last
// windowed position + size, plus a maximized flag for the work-area-snap state.
//
// PINNED INVARIANT — position/size ALWAYS hold the windowed rect:
//   • ToggleDockMaximize writes maximized=true with NO rect change on the maximize branch;
//     rect is rewritten only on the restore branch.
//   • WM_EXITSIZEMOVE only ever fires from a WINDOWED sizemove because edges are dead while
//     at work area (DockWndProc WM_NCHITTEST skips edge zones when at-work-area;
//     HTCAPTION-while-maximized goes through 3.6c drag-restore which un-maximizes mid-drag
//     before any EXITSIZEMOVE fires).
//   • Open's maximized-branch seeds s_dockPreMaxRect from the persisted windowed rect and
//     creates the dock directly at work area. The invariant is what makes this seeding
//     correct: the persisted rect IS the trustworthy pre-max rect.
//
// Degenerate case (accepted, doc-commented at WM_EXITSIZEMOVE): if the user manually
// pixel-perfect-resizes a windowed dock to land EXACTLY at work-area dimensions,
// WM_EXITSIZEMOVE will read at-work-area=true without a prior toggle. The handler then
// flips maximized=true while leaving position/size untouched (invariant preserved). The
// dock then behaves as maximized but s_dockPreMaxRect carries whatever was last seeded —
// recoverable: any subsequent drag-restore or windowed-resize reestablishes a useful
// pre-max rect.
//
// First-run sentinel: size==(0,0) → centered 720×520 default at Editor_DockWindow_Open.
// Mirrors the editor viewport's sentinel at main.cpp.
struct DockSettings {
    WinPos  position;
    WinSize size;
    bool    maximized = false;
};

struct UserSettings {
    int            version = 1;
    WindowSettings window;
    EditorSettings editor;
    DockSettings   dock;
    std::wstring   profile;  // active profile name; empty → first profile in g_cfg.profiles
};

// ─── JSON primitives ──────────────────────────────────────────────────────
// Position-tracking parser primitives operating on the post-decode UTF-16
// string. Consumed inside this TU by every Load*, and across TUs by the
// content parser (main.cpp ParseJElement / ParseCarousels) until 12b
// migrates it. Hand-rolled — small, deterministic, dependency-free.
void                                                 JSkipWS     (const std::wstring& s, size_t& p);
std::wstring                                         JReadStr    (const std::wstring& s, size_t& p);
size_t                                               JMatchClose (const std::wstring& s, size_t pos);
std::wstring                                         JGetVal     (const std::wstring& obj, const std::wstring& key);
std::vector<std::wstring>                            JArrayElems (const std::wstring& arr);
std::vector<std::pair<std::wstring,std::wstring>>    JObjectEntries(const std::wstring& obj);

// ─── JLoad helpers ────────────────────────────────────────────────────────
// Conditional field loaders: write `out` only when `key` is present in the
// JSON block. Missing keys preserve struct defaults so config.json carries
// overrides only. Pair-with-Parse* below to handle enum/style values.
void JLoadF(const std::wstring& blk, const wchar_t* key, float&        out);
void JLoadI(const std::wstring& blk, const wchar_t* key, int&          out);
void JLoadB(const std::wstring& blk, const wchar_t* key, bool&         out);
void JLoadS(const std::wstring& blk, const wchar_t* key, std::wstring& out);

// ─── Color + style parsers ────────────────────────────────────────────────
// ParseHexColor: accepts "#RRGGBB" or "#RRGGBBAA" (alpha optional).
// ParseColorSpec: accepts "#RRGGBB" or "linear(angle,stop,...)" — the
// gradient string surface the renderer expects for every gradient-bearing
// field (region backgrounds / overlays / shadows / text gradients).
D2D1_COLOR_F ParseHexColor(const std::wstring& hex);
ColorSpec    ParseColorSpec(const std::wstring& val);

// Font weight / style token parsers. Token vocabulary mirrors the JSON authoring surface
// ("thin" / "light" / "regular" / "medium" / "semibold" / "bold" / "extrabold" / "black"
// for weight; "italic" / "oblique" / "normal" for style).
DWRITE_FONT_WEIGHT ParseFontWeight(const std::wstring& s);
DWRITE_FONT_STYLE  ParseFontStyle (const std::wstring& s);

// Inverse helpers — token-emit for the serializer side. Round-trip with the Parse* peers:
// ParseFontWeight(FontWeightStr(w)) == w for every non-default w. Exposed for
// src/markup/markup_serialize.cpp.
const wchar_t* FontWeightStr(DWRITE_FONT_WEIGHT w);
const wchar_t* FontStyleStr (DWRITE_FONT_STYLE  s);

// ColorSpec → string the parser round-trips. Solid emits "#RRGGBB" or "#RRGGBBAA" (alpha <
// 1); gradient emits "linear(angle,#hex pct%,...)" matching ParseColorSpec's accepted form.
std::wstring EmitColorSpecValue(const ColorSpec& cs);

// Float → string with %.3f precision, trailing zeros and dangling '.' stripped. Empty
// result coerces to "0". Reuse target for any serializer emitting float-bearing content.
// Strip-trailing-zeros rule is what makes G2 idempotence trivial — "37.000" and "37.0" both
// emit as "37".
std::wstring FmtFloat3(float v);

// ─── Top-level loaders ────────────────────────────────────────────────────
// LoadAppConfig: parse config.json into a fresh AppConfig. Post-32.5 the
// file holds only the `global` block (window + spacing + runtime_window
// defaults); per-profile state lives in profiles/<slug>.json, loaded by
// LoadProfilesFromDirectory. Called once at startup by WinMain.
//
// LoadUserSettings / SaveUserSettings: parse / write settings.json.
// Called from WinMain (load) and from Editor_DispatchMenuCmd + WndProc's
// WM_MOVE / WM_SIZE handlers (save). Utf8FromW is the wide-to-UTF-8
// adapter SaveUserSettings uses; published because the saver lives here
// but the only meaningful UTF-8 conversion we do project-wide.
//
// LoadColors: parse colors.json. Returns the badge palette map (assigned
// to g_badgeStyles at the call site) AND writes the five color globals
// declared below as a side effect. Called from InitD2D.
//
// EmitAllProfilesValidationReport: per-profile validation summary to
// OutputDebugStringW. Called from WinMain after LoadAppConfig.
//
// DumpAllProfilesToDir: writes one deterministic dump file per profile
// to `dir` and returns whether every write succeeded. Called from
// WinMain when GLAZELINE_LAYOUT_DUMP_DIR is set (dump mode).
AppConfig                          LoadAppConfig(const wchar_t* path);
// outFileExists (optional) reports whether the settings file existed at
// load time. Distinguishes first-run (use work-area defaults) from
// returning-user-with-defaulted-fields (restore persisted state even if
// it happens to be all-zero).
UserSettings                       LoadUserSettings(const wchar_t* path, bool* outFileExists = nullptr);
std::string                        Utf8FromW(const std::wstring& w);
void                               SaveUserSettings(const wchar_t* path, const UserSettings& s);

// Section-level equality predicate. Used by Persist_IsProfileDirty
// (editor_persist.cpp) to compare current state vs the loaded baseline.
// All comparisons are deep — recursive for ProfileLayout, element-wise for
// zones[], field-wise for the chrome config tree.
bool ProfilesSectionsAllEqual(const DisplayProfile& a, const DisplayProfile& b);

std::map<std::wstring, BadgeStyle> LoadColors(const wchar_t* path);
void                               EmitAllProfilesValidationReport(bool verbose);
bool                               DumpAllProfilesToDir(const std::wstring& dir, float winW, float winH);

// comprehensive resolved-profile dump. Mirror of DumpAllProfilesToDir but emits every field
// of every per-profile section as deterministic key=value lines, one file per profile.
// Caller controls invocation point and exit policy — function returns after writing; it
// does not early-exit the process.
bool                               DumpAllResolvedProfilesToDir(const std::wstring& dir, float winW, float winH);

// ─── file-split (per-profile files) ─────────────────────────────
// Filename derivation: lowercase, whitespace→hyphen, strip non-[a-z0-9-], collapse hyphens,
// trim leading/trailing. Empty result → empty string; caller decides interactive-reject vs
// migration-disambiguate policy.
std::wstring                       DeriveProfileSlug(const std::wstring& name);

// Drop a UTF-8 byte order mark. Some Windows editors add one; the JSON reader
// would otherwise miss the first key.
void                               StripUtf8Bom(std::string& bytes);

// Per-profile full-document serializer. Emits the entire authored surface of a
// DisplayProfile inside a top-level `{ "name": ..., ... }` envelope. Field order is fixed;
// floats use the same %g-style emit. Round-trip stable: parse → re-emit → byte-identical.
std::wstring                       SerializeProfileToFile(const DisplayProfile& current);

// Parse a single-profile JSON document into `out`. Returns true on success;
// false on parse error (errors collected into out.layout.errors[] for the
// validation report path). The file's `name` field becomes out.name; the
// `profile_layout` block parses via the existing role-strict parser.
bool                               LoadProfileFromFile(const wchar_t* path,
                                                       DisplayProfile& out);

// Atomic per-profile file writer. Writes content to `<path>.tmp` then
// MoveFileEx-replaces. Returns true on success.
bool                               WriteProfileFile(const wchar_t* path,
                                                    const std::wstring& content);

// Scan `dir` for *.json (excluding _template.json), parse each as a single
// profile, append to cfg.profiles[]. Returns true on success (zero failures);
// false otherwise. Profile-name uniqueness validated post-scan: duplicate
// `name` field across files → hard error logged + later-loaded skipped.
bool                               LoadProfilesFromDirectory(const wchar_t* dir,
                                                             AppConfig& cfg);

// Parse `_template.json` and populate cfg.{typography, animation, effects,
// layout.brand, layout.clock} as the bootstrap source for new profiles.
// Returns true on success. Falls back silently to struct defaults if file
// missing — the template is convenience, not a hard requirement.
bool                               LoadProfileTemplate(const wchar_t* path,
                                                       AppConfig& cfg);

// ─── Color globals owned by LoadColors ────────────────────────────────────
// Definitions live in main.cpp (next to g_colBg / g_clockBg, the two
// equivalents that 9d Shape A already dropped `static` on). LoadColors
// writes all five from this TU; main.cpp's render path + content parser
// reads them in-TU. Same shape as 9d: writer in domain TU, consumer-or-
// shared storage stays at the consumer.
extern ColorSpec                            g_brandBg;
extern ColorSpec                            g_brandText;
extern ColorSpec                            g_clockText;
extern ColorSpec                            g_colText;
extern std::map<std::wstring, D2D1_COLOR_F> g_textColors;
