// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor persistence — implementation.
//
// See editor_persist.h for the ownership model + invariants.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>

#include <map>
#include <string>
#include <vector>

#include "editor_persist.h"
#include "editor_input.h"                // Editor_DragCachedDirtyForProfile
#include "editor_undo.h"                 // Editor_Undo_ClearForProfile
#include "../app_config.h"               // AppConfig (full definition for snapshot copy)
#include "../scene_types.h"              // DisplayProfile
#include "../config/config_parse.h"      // UserSettings, SaveUserSettings,
                                         // SerializeProfileToFile, WriteProfileFile,
                                         // LoadProfileFromFile, DeriveProfileSlug,
                                         // ProfilesSectionsAllEqual

// ─── Externs from main.cpp ─────────────────────────────────────────────────
extern AppConfig    g_cfg;
extern UserSettings g_settings;
extern std::wstring g_settingsPath;
extern std::wstring g_profilesDir;   // per-profile file directory
extern int          g_activeProfileIdx;

// Layout pipeline mutator. Rebuilds the layout tree against the active
// profile + window dims. Called after Save (precision round-trip refresh)
// and after Discard (revert visualization).
void ApplyFullLayoutPipeline();

// ─── File-static baseline snapshot ─────────────────────────────────────────
// Captured once at boot (Persist_SnapshotLoadedBaseline) after profile
// files have been parsed into g_cfg. Refreshed per-save (in-place) so
// post-save dirty-check returns false. Discard reverts g_cfg.profiles[idx]
// from here. Keyed by profile name — names are stable across the layout
// mutations the editor performs (drag-reorder mutates zones[] order
// inside a profile, never the profile's own name).
namespace {

bool g_baselineTaken = false;
std::vector<DisplayProfile> g_baselineProfiles;

// Deep-clone helpers — recursive because LayoutChild owns
// unique_ptr<ProfileLayout> for nested containers, so the default
// implicit copy is deleted.

std::unique_ptr<ProfileLayout> CloneProfileLayoutPtr(const ProfileLayout& src);

LayoutChild CloneLayoutChild(const LayoutChild& src) {
    LayoutChild out;
    out.zoneId    = src.zoneId;
    out.size      = src.size;
    out.flex      = src.flex;
    out.hasSize   = src.hasSize;
    out.hasFlex   = src.hasFlex;
    out.colSpan   = src.colSpan;
    out.rowSpan   = src.rowSpan;
    out.width     = src.width;
    out.height    = src.height;
    out.hasWidth  = src.hasWidth;
    out.hasHeight = src.hasHeight;
    // B: x/y/hasX/hasY retired with LayoutChild's absolute fields.
    out.align     = src.align;
    out.col       = src.col;
    out.row       = src.row;
    out.hasCol    = src.hasCol;
    out.hasRow    = src.hasRow;
    if (src.nested) out.nested = CloneProfileLayoutPtr(*src.nested);
    return out;
}

std::unique_ptr<ProfileLayout> CloneProfileLayoutPtr(const ProfileLayout& src) {
    auto out = std::make_unique<ProfileLayout>();
    out->type       = src.type;
    out->rowGap     = src.rowGap;
    out->columnGap  = src.columnGap;
    out->columns    = src.columns;
    out->rows       = src.rows;
    out->validateOk = src.validateOk;
    out->failedSource = src.failedSource;
    out->hadBlock   = src.hadBlock;
    out->padLeft    = src.padLeft;
    out->padRight   = src.padRight;
    out->padTop     = src.padTop;
    out->padBottom  = src.padBottom;
    for (const auto& ch : src.children)
        out->children.push_back(CloneLayoutChild(ch));
    return out;
}

ProfileLayout CloneProfileLayoutByValue(const ProfileLayout& src) {
    ProfileLayout out;
    out.type       = src.type;
    out.rowGap     = src.rowGap;
    out.columnGap  = src.columnGap;
    out.columns    = src.columns;
    out.rows       = src.rows;
    out.validateOk = src.validateOk;
    out.failedSource = src.failedSource;
    out.hadBlock   = src.hadBlock;
    out.padLeft    = src.padLeft;
    out.padRight   = src.padRight;
    out.padTop     = src.padTop;
    out.padBottom  = src.padBottom;
    for (const auto& ch : src.children)
        out.children.push_back(CloneLayoutChild(ch));
    return out;
}

DisplayProfile CloneProfileForSnapshot(const DisplayProfile& src) {
    DisplayProfile out;
    out.name         = src.name;
    out.sourcePath   = src.sourcePath;
    out.containerWidth  = src.containerWidth;
    out.containerHeight = src.containerHeight;
    out.brandWidth   = src.brandWidth;
    out.clockWidth   = src.clockWidth;
    out.zones        = src.zones;
    out.layout       = CloneProfileLayoutByValue(src.layout);
    out.chrome       = src.chrome;
    out.typography   = src.typography;
    if (src.effects)
        out.effects = std::make_unique<EffectsConfig>(*src.effects);
    if (src.animationOverrides)
        out.animationOverrides =
            std::make_unique<std::map<std::wstring, AnimationOverride>>(*src.animationOverrides);
    out.brandChrome = src.brandChrome;
    out.clockChrome = src.clockChrome;
    // debugRects intentionally NOT snapshotted — compile-time output, not authored.
    return out;
}

const DisplayProfile* FindBaseline(const std::wstring& name) {
    for (const auto& p : g_baselineProfiles)
        if (p.name == name) return &p;
    return nullptr;
}

// Refresh the baseline for `name` from the current g_cfg state (which the
// caller has already aligned with what was just written to disk, post any
// precision round-trip via re-parse). Linear scan + in-place replace; append
// if missing.
void RefreshBaselineFromCfg(const std::wstring& name) {
    for (const auto& p : g_cfg.profiles) {
        if (p.name != name) continue;
        for (auto& base : g_baselineProfiles) {
            if (base.name == name) {
                base = CloneProfileForSnapshot(p);
                return;
            }
        }
        g_baselineProfiles.push_back(CloneProfileForSnapshot(p));
        return;
    }
}

// Re-load g_cfg.profiles[idx] from the just-written per-profile file (the precision
// round-trip —). Without this, EmitNumberF's %g truncation leaves in-memory at slightly
// different bit pattern than on-disk, so ProfilesSectionsAllEqual reports the profile as
// still dirty after save. Reload bakes the truncation into memory.
//
// was RoundTripProfileThroughOverride; now reads the profile file we just wrote rather than
// re-parsing an override block.
void RoundTripProfileFromFile(int idx, const std::wstring& filePath) {
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile reloaded;
    if (LoadProfileFromFile(filePath.c_str(), reloaded)) {
        g_cfg.profiles[(size_t)idx] = std::move(reloaded);
    }
}

// Where a profile is saved: the file it came from, or a name derived from the
// profile name for one that has never been on disk.
std::wstring ProfileFilePathFor(const DisplayProfile& p) {
    if (!p.sourcePath.empty()) return p.sourcePath;
    std::wstring slug = DeriveProfileSlug(p.name);
    if (slug.empty()) slug = L"untitled";
    std::wstring dir = g_profilesDir;
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir.push_back(L'\\');
    std::wstring path = dir + slug + L".json";
    for (int n = 2; GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; ++n)
        path = dir + slug + L"-" + std::to_wstring(n) + L".json";   // never overwrite another profile
    return path;
}

}  // anonymous namespace

// ─── Lifecycle ─────────────────────────────────────────────────────────────

void Persist_SnapshotLoadedBaseline(const AppConfig& cfg) {
    g_baselineProfiles.clear();
    g_baselineProfiles.reserve(cfg.profiles.size());
    for (const auto& p : cfg.profiles)
        g_baselineProfiles.push_back(CloneProfileForSnapshot(p));
    g_baselineTaken = true;
}

DisplayProfile Persist_CloneProfile(const DisplayProfile& src) {
    return CloneProfileForSnapshot(src);
}

// Public LayoutChild deep-clone (header-declared for clipboard use).
// Thin forwarder to the file-static CloneLayoutChild — same primitive,
// publicly named so editor_input.cpp's clipboard can reach it without
// duplicating the recursive clone logic.
LayoutChild Persist_CloneLayoutChild(const LayoutChild& src) {
    return CloneLayoutChild(src);
}

// ─── Dirty queries ─────────────────────────────────────────────────────────

bool Persist_IsProfileDirty(int idx) {
    if (!g_baselineTaken) return false;
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return false;
    // Drag-flicker suppression — same mechanism as the prior drafts module.
    // While drag-reorder is mid-flight on this profile, return the pre-drag
    // cached value; zones[] mutates per midpoint-cross and the toolbar would
    // flicker on every boundary otherwise.
    bool dragCached = false;
    if (Editor_DragCachedDirtyForProfile(idx, dragCached)) return dragCached;
    const DisplayProfile& cur = g_cfg.profiles[(size_t)idx];
    const DisplayProfile* baseline = FindBaseline(cur.name);
    if (!baseline) return true;  // unknown name (runtime add?) → treat as dirty
    return !ProfilesSectionsAllEqual(cur, *baseline);
}

int Persist_DirtyCount() {
    int n = 0;
    for (int i = 0; i < (int)g_cfg.profiles.size(); ++i)
        if (Persist_IsProfileDirty(i)) ++n;
    return n;
}

std::vector<std::wstring> Persist_DirtyProfileNames() {
    std::vector<std::wstring> out;
    for (int i = 0; i < (int)g_cfg.profiles.size(); ++i) {
        if (Persist_IsProfileDirty(i))
            out.push_back(g_cfg.profiles[(size_t)i].name);
    }
    return out;
}

// ─── Save ──────────────────────────────────────────────────────────────────

bool Persist_SaveProfile(int idx) {
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return false;
    if (!g_baselineTaken) {
        OutputDebugStringW(L"[glazeline] persist: SaveProfile called before "
                           L"baseline snapshot — bailing\n");
        return false;
    }
    const DisplayProfile& cur = g_cfg.profiles[(size_t)idx];

    // Write per-profile file atomically (tmp + rename).
    const std::wstring filePath = ProfileFilePathFor(cur);
    const std::wstring content  = SerializeProfileToFile(cur);
    if (!WriteProfileFile(filePath.c_str(), content)) {
        wchar_t dbg[512];
        _snwprintf_s(dbg, _TRUNCATE, L"[glazeline] persist: SaveProfile FAILED to write '%ls'\n",
                   filePath.c_str());
        OutputDebugStringW(dbg);
        return false;
    }

    // Precision round-trip: reload the just-written file into g_cfg. EmitNumberF's %g
    // truncation can shift bit patterns; loading the file bakes the truncation into memory
    // so post-save dirty-check returns false.
    RoundTripProfileFromFile(idx, filePath);
    RefreshBaselineFromCfg(cur.name);
    ApplyFullLayoutPipeline();

    wchar_t dbg[512];
    _snwprintf_s(dbg, _TRUNCATE, L"[glazeline] persist: saved profile '%ls' → '%ls'\n",
               cur.name.c_str(), filePath.c_str());
    OutputDebugStringW(dbg);
    return true;
}

int Persist_SaveAll() {
    if (!g_baselineTaken) return 0;
    int touched = 0;
    for (int i = 0; i < (int)g_cfg.profiles.size(); ++i) {
        if (!Persist_IsProfileDirty(i)) continue;
        if (Persist_SaveProfile(i)) ++touched;
    }
    if (touched > 0) {
        wchar_t dbg[128];
        swprintf_s(dbg, L"[glazeline] persist: SaveAll wrote %d profile(s)\n", touched);
        OutputDebugStringW(dbg);
    }
    return touched;
}

// ─── Discard ───────────────────────────────────────────────────────────────

namespace {

void RevertProfileFromBaseline(int idx) {
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return;
    const std::wstring name = g_cfg.profiles[(size_t)idx].name;
    const DisplayProfile* baseline = FindBaseline(name);
    if (!baseline) return;
    g_cfg.profiles[(size_t)idx] = CloneProfileForSnapshot(*baseline);
}

}  // anonymous namespace

bool Persist_DiscardProfile(int idx) {
    if (!g_baselineTaken) return false;
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return false;
    RevertProfileFromBaseline(idx);
    Editor_Undo_ClearForProfile(idx);
    if (idx == g_activeProfileIdx) ApplyFullLayoutPipeline();
    return true;
}

int Persist_DiscardAll() {
    if (!g_baselineTaken) return 0;
    int reverted = 0;
    for (int i = 0; i < (int)g_cfg.profiles.size(); ++i) {
        if (!Persist_IsProfileDirty(i)) continue;
        RevertProfileFromBaseline(i);
        Editor_Undo_ClearForProfile(i);
        ++reverted;
    }
    if (reverted > 0 && g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        ApplyFullLayoutPipeline();
    }
    if (reverted > 0) {
        wchar_t dbg[128];
        swprintf_s(dbg, L"[glazeline] persist: DiscardAll reverted %d profile(s)\n", reverted);
        OutputDebugStringW(dbg);
    }
    return reverted;
}

// ─── Concurrency-notes policy helper ───────────────────────────────────────

bool Persist_BlockExternalReload() {
    return Persist_DirtyCount() > 0;
}

void Persist_EmitExternalReloadSuppressedWarning(const wchar_t* reloadSrc) {
    wchar_t msg[256];
    const int dc = Persist_DirtyCount();
    _snwprintf_s(msg, _TRUNCATE,
        L"[glazeline] external reload from '%ls' SUPPRESSED — %d profile(s) "
        L"have unsaved edits; save or discard via the editor first\n",
        (reloadSrc && *reloadSrc) ? reloadSrc : L"unknown", dc);
    OutputDebugStringW(msg);
}
