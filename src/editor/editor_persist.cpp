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
#include "../render/render_layout.h"     // ResolveWindowHeight, ArtboardHeight (discard trace)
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
void RefreshActiveProfileResourcesKeepWindow();   // main.cpp — strip height, fonts, logo; window untouched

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

// Each layout file's last-write time and size as the editor last read or wrote it, keyed by
// path (Persist_FileChangedOnDisk).
struct FileStamp { FILETIME written{}; ULONGLONG size = 0; bool exists = false; };
std::map<std::wstring, FileStamp> g_fileStamps;

FileStamp ReadStamp(const std::wstring& path) {
    FileStamp st;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!path.empty() && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        st.written = fad.ftLastWriteTime;
        st.size    = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        st.exists  = true;
    }
    return st;
}

void RecordStamp(const std::wstring& path) {
    if (!path.empty()) g_fileStamps[path] = ReadStamp(path);
}

// Deep-clone helpers — recursive because LayoutChild owns
// unique_ptr<ProfileLayout> for nested containers, so the default
// implicit copy is deleted.

std::unique_ptr<ProfileLayout> CloneProfileLayoutPtr(const ProfileLayout& src);

LayoutChild CloneLayoutChild(const LayoutChild& src) {
    LayoutChild out;
    out.zoneId    = src.zoneId;
    out.w         = src.w;
    out.h         = src.h;
    out.margin    = src.margin;
    out.colSpan   = src.colSpan;
    out.rowSpan   = src.rowSpan;
    // B: x/y/hasX/hasY retired with LayoutChild's absolute fields.
    out.align     = src.align;
    out.col       = src.col;
    out.row       = src.row;
    out.hasCol    = src.hasCol;
    out.hasRow    = src.hasRow;
    out.widget       = src.widget;
    out.stripContent = src.stripContent;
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
    out->errors     = src.errors;   // parse errors: nothing recompiles them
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
    out.errors     = src.errors;    // parse errors: nothing recompiles them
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
    out.hasBrandGap  = src.hasBrandGap;
    out.brandGap     = src.brandGap;
    out.hasClockGap  = src.hasClockGap;
    out.clockGap     = src.clockGap;
    out.zones        = src.zones;
    out.layout       = CloneProfileLayoutByValue(src.layout);
    out.strip        = CloneProfileLayoutByValue(src.strip);
    out.stripGroupedOnLoad = src.stripGroupedOnLoad;
    out.parkedBrandW = src.parkedBrandW;
    out.parkedClockW = src.parkedClockW;
    out.format1Source = src.format1Source;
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

// Save and Discard replace the whole profile, layout tree included. A drag in flight holds
// pointers into that tree, so it is cancelled first, as Undo does.
void CancelDragBeforeReplacing(int idx) {
    if (idx == g_activeProfileIdx && Editor_IsDragActive()) Editor_CancelDrag(L"profile-replaced");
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
    g_fileStamps.clear();
    for (const auto& p : cfg.profiles) {
        g_baselineProfiles.push_back(CloneProfileForSnapshot(p));
        RecordStamp(p.sourcePath);
    }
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

extern bool Editor_InspectorTraceEnabled();
extern void Editor_InspectorTrace(const wchar_t* line);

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
    CancelDragBeforeReplacing(idx);
    const DisplayProfile& cur = g_cfg.profiles[(size_t)idx];

    // A read-only layout (an older file whose layout section can't be read) is never
    // written; the editor's banner says why. Not a failure: there is nothing to save.
    if (IsLayoutReadOnly(cur)) {
        const std::wstring line = L"[glazeline] persist: '" + cur.name +
                                  L"' is read-only; not saved\n";
        OutputDebugStringW(line.c_str());
        if (Editor_InspectorTraceEnabled()) Editor_InspectorTrace(line.c_str());
        return true;
    }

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
    RecordStamp(filePath);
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

// ─── Changed on disk ───────────────────────────────────────────────────────

bool Persist_FileChangedOnDisk(int idx) {
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return false;
    const std::wstring& path = g_cfg.profiles[(size_t)idx].sourcePath;
    if (path.empty()) return false;
    auto it = g_fileStamps.find(path);
    if (it == g_fileStamps.end()) return false;   // not read through the editor's load
    const FileStamp now = ReadStamp(path);
    const FileStamp& was = it->second;
    if (now.exists != was.exists) return true;
    if (!now.exists) return false;
    return CompareFileTime(&now.written, &was.written) != 0 || now.size != was.size;
}

// ─── Discard ───────────────────────────────────────────────────────────────

namespace {

void RevertProfileFromBaseline(int idx) {
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return;
    const std::wstring name = g_cfg.profiles[(size_t)idx].name;
    const DisplayProfile* baseline = FindBaseline(name);
    if (!baseline) return;
    CancelDragBeforeReplacing(idx);
    g_cfg.profiles[(size_t)idx] = CloneProfileForSnapshot(*baseline);
}

// Test trace: the strip's height as the reverted layout gives it, and the canvas's.
void TraceDiscard(int reverted) {
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t line[128];
    swprintf_s(line, L"[editor] discard reverted=%d strip_h=%g canvas_h=%g\n",
               reverted, ResolveWindowHeight(), ArtboardHeight());
    Editor_InspectorTrace(line);
}

}  // anonymous namespace

bool Persist_DiscardProfile(int idx) {
    if (!g_baselineTaken) return false;
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return false;
    RevertProfileFromBaseline(idx);
    Editor_Undo_ClearForProfile(idx);
    if (idx == g_activeProfileIdx) {
        // The strip's height, fonts and logo as the file has them; the window keeps its size.
        RefreshActiveProfileResourcesKeepWindow();
        ApplyFullLayoutPipeline();
    }
    TraceDiscard(1);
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
        RefreshActiveProfileResourcesKeepWindow();   // as Persist_DiscardProfile
        ApplyFullLayoutPipeline();
    }
    TraceDiscard(reverted);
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
