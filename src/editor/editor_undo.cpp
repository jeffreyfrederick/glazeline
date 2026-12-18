// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor undo / redo — implementation.
//
// See editor_undo.h for the architectural rationale + ownership invariants.
//
// Storage shape (file-static):
//
//   • s_pending[name]            — at-most-one pre snapshot per profile (keyed by profile
//     name so cross-profile drag during a session doesn't collide). Built by Begin,
//     consumed by Commit, dropped by Abort.
//   • s_undoStacks[name]         — vector of EditCommand entries, newest last. push_back on
//     Commit, pop_back on Undo. Capped at kMaxUndoDepth per profile.
//   • s_redoStacks[name]         — symmetric. Pushed by Undo, popped by Redo. Cleared on
//     every Commit (a new edit invalidates the redo future) and on every ClearForProfile.
//
// Both stacks hold full DisplayProfile clones via Persist_CloneProfile. Undo and Redo move
// the same immutable { before, after } command between stacks.
//
// Selection restore: ApplyFullLayoutPipeline rebuilds debugRects and zeros
// g_editorSelectIdx. After the pipeline runs we scan the rebuilt debugRects for the
// captured selectionZoneId and re-resolve. Container selection (empty zoneId) clears,
// matching the documented post-recompile contract.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "editor_undo.h"
#include "editor_persist.h"               // Persist_CloneProfile
#include "editor_input.h"                // g_editorSelectIdx, g_editorSelectT, g_editorChromeSel
#include "editor_widgets.h"              // Editor_Widget_FromSel, Editor_Widget_IsOnStrip
#include "editor_inspector.h"            // Editor_InspectorTrace
#include "../app_config.h"               // AppConfig
#include "../scene_types.h"              // DisplayProfile, LayoutDebugRect
#include "../config/config_parse.h"      // ProfilesSectionsAllEqual

// ─── Externs from main.cpp ─────────────────────────────────────────────────
extern AppConfig g_cfg;
extern int       g_activeProfileIdx;

// Pipeline reapply lives in render_layout (called from elsewhere via the
// editor_persist forward decl; we use the same pattern).
void ApplyFullLayoutPipeline();
void RefreshActiveProfileResourcesKeepWindow();  // main.cpp

// ─── File-static state ─────────────────────────────────────────────────────
namespace {

constexpr int kMaxUndoDepth = 100;

// The class main.cpp registers its one top-level window under.
constexpr wchar_t kMainWindowClass[] = L"GlazelineTicker";

// This thread's main window. Begin and Commit take no window, so it is looked up.
HWND MainWindow() {
    HWND found = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND h, LPARAM lp) -> BOOL {
        wchar_t cls[64];
        if (GetClassNameW(h, cls, (int)std::size(cls)) && wcscmp(cls, kMainWindowClass) == 0) {
            *(HWND*)lp = h;
            return FALSE;
        }
        return TRUE;
    }, (LPARAM)&found);
    return found;
}

// The main window's outer size, or 0 x 0 when there is none.
SIZE MainWindowSize() {
    SIZE s{};
    RECT r;
    if (HWND h = MainWindow(); h && GetWindowRect(h, &r)) s = { r.right - r.left, r.bottom - r.top };
    return s;
}

bool SameSize(SIZE a, SIZE b) { return a.cx == b.cx && a.cy == b.cy; }

struct EditCommand {
    DisplayProfile before;
    DisplayProfile after;
    std::wstring   selectionZoneId;   // restored on Undo/Redo when non-empty
    // The selected widget (brand / clock) before and after the step: Undo restores the
    // first, Redo the second (None: no widget was selected).
    EditorChromeSel widgetBefore = EditorChromeSel::None;
    EditorChromeSel widgetAfter  = EditorChromeSel::None;
    // The window's outer size at Begin and at Commit. When the step changed it (a strip size
    // the window grew to fit), Undo puts the first back and Redo the second; otherwise
    // neither touches the window.
    SIZE           windowBefore{};
    SIZE           windowAfter{};
    unsigned long long serial = 0;    // order of pushing, for Editor_Undo_DropSince
    // A step over several layouts (Editor_Undo_CommitMany): the other layouts it changed,
    // by name, each with its own before and after. Empty for an ordinary step.
    struct OtherLayout { std::wstring name; DisplayProfile before; DisplayProfile after; };
    std::vector<OtherLayout> others;
};

unsigned long long s_serial = 0;      // last serial handed out
unsigned long long s_version = 0;     // Editor_Undo_Version

struct PendingPre {
    DisplayProfile  snapshot;
    EditorChromeSel widget = EditorChromeSel::None;   // the widget selected at Begin
    SIZE            window{};                         // the window's outer size at Begin
    bool            active = false;
};

// The selected widget, or None when a zone (or nothing) is selected.
EditorChromeSel SelectedWidget() {
    return (g_editorSelectIdx < 0) ? g_editorChromeSel : EditorChromeSel::None;
}

// Keyed by profile name (std::wstring) — survives layout mutations because
// profile name is not part of the edit surface. (Renaming a profile is not
// an in-editor operation; profile names only change via config.json edit.)
std::map<std::wstring, PendingPre>               s_pending;
std::map<std::wstring, std::vector<EditCommand>> s_undoStacks;
std::map<std::wstring, std::vector<EditCommand>> s_redoStacks;

// Editor_Undo_BeginMany's snapshots of the layouts other than the active one, by name.
std::vector<std::pair<std::wstring, DisplayProfile>> s_pendingOthers;

int ProfileIndexByName(const std::wstring& name) {
    for (int i = 0; i < (int)g_cfg.profiles.size(); ++i)
        if (g_cfg.profiles[(size_t)i].name == name) return i;
    return -1;
}

const wchar_t* ProfileNameAt(int idx) {
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return nullptr;
    return g_cfg.profiles[(size_t)idx].name.c_str();
}

// Reassign g_cfg.profiles[idx] to a fresh clone, run the pipeline, restore
// selection by zoneId, or the widget the step had selected. Used by both Undo and Redo.
// The window is sized to `window` only when `resizeWindow` (the step changed the window);
// otherwise it keeps the size it has, even one under the editor's minimum.
void ApplyProfileAndRestoreSelection(int idx,
                                     const DisplayProfile& target,
                                     const std::wstring& selectionZoneId,
                                     EditorChromeSel widget,
                                     HWND hwnd,
                                     bool resizeWindow = false,
                                     SIZE window = {})
{
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return;
    g_cfg.profiles[(size_t)idx] = Persist_CloneProfile(target);
    if (idx == g_activeProfileIdx) {
        if (resizeWindow && hwnd && window.cx > 0 && window.cy > 0)
            SetWindowPos(hwnd, nullptr, 0, 0, window.cx, window.cy,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        // The edit may have changed the canvas size, not just its contents.
        RefreshActiveProfileResourcesKeepWindow();
        ApplyFullLayoutPipeline();
        DisplayProfile& p = g_cfg.profiles[(size_t)idx];
        if (!selectionZoneId.empty()) {
            for (int i = 0; i < (int)p.debugRects.size(); ++i) {
                if (p.debugRects[(size_t)i].zoneId == selectionZoneId) {
                    g_editorSelectIdx = i;
                    g_editorSelectT   = 1.0f;   // skip the fade-in flash
                    g_editorChromeSel = EditorChromeSel::None;
                    break;
                }
            }
        }
        WidgetKind wk;
        if (g_editorSelectIdx < 0 && Editor_Widget_FromSel(widget, &wk) &&
            Editor_Widget_IsOnStrip(p, wk)) {
            g_editorChromeSel = widget;
            g_editorSelectT   = 1.0f;
        }
        // A widget the restored layout no longer shows cannot stay selected.
        if (Editor_Widget_FromSel(g_editorChromeSel, &wk) && !Editor_Widget_IsOnStrip(p, wk))
            g_editorChromeSel = EditorChromeSel::None;
    }
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
}

// The other layouts of a step over several (Undo: `toBefore`, Redo: the reverse). A layout is
// set only while it still holds what the step left it with (`from`); one changed since keeps
// its changes and is named on the status line.
void ApplyOtherLayouts(EditCommand& cmd, bool toBefore, HWND hwnd) {
    if (cmd.others.empty()) return;
    std::wstring kept;
    int restored = 0;
    for (auto& o : cmd.others) {
        const int idx = ProfileIndexByName(o.name);
        const DisplayProfile& from = toBefore ? o.after : o.before;
        const DisplayProfile& to   = toBefore ? o.before : o.after;
        if (idx < 0 || !ProfilesSectionsAllEqual(g_cfg.profiles[(size_t)idx], from)) {
            if (!kept.empty()) kept += L", ";
            kept += o.name;
            continue;
        }
        ApplyProfileAndRestoreSelection(idx, to, std::wstring{}, EditorChromeSel::None, hwnd);
        ++restored;
    }
    if (Editor_InspectorTraceEnabled()) {
        const std::wstring line = std::wstring(L"[editor] undo-many ") +
                                  (toBefore ? L"undo" : L"redo") + L" layouts=" +
                                  std::to_wstring(restored) + L" kept=\"" + kept + L"\"\n";
        Editor_InspectorTrace(line.c_str());
    }
    if (!kept.empty() && g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size()) {
        const std::wstring note = kept + L" changed since and kept its changes.";
        Editor_Widget_SetStripNote(g_cfg.profiles[(size_t)g_activeProfileIdx], note.c_str());
    }
}

}  // anonymous namespace

// ─── Begin / Commit / Abort ────────────────────────────────────────────────

void Editor_Undo_Begin(int profileIdx) {
    const wchar_t* name = ProfileNameAt(profileIdx);
    if (!name) return;
    PendingPre& slot = s_pending[name];
    slot.snapshot = Persist_CloneProfile(g_cfg.profiles[(size_t)profileIdx]);
    slot.widget   = SelectedWidget();
    slot.window   = MainWindowSize();
    slot.active   = true;
}

void Editor_Undo_Commit(int profileIdx, const std::wstring& selectionZoneId) {
    const wchar_t* name = ProfileNameAt(profileIdx);
    if (!name) return;
    auto it = s_pending.find(name);
    if (it == s_pending.end() || !it->second.active) return;

    const DisplayProfile& cur = g_cfg.profiles[(size_t)profileIdx];
    if (IsLayoutReadOnly(cur) && !ProfilesSectionsAllEqual(it->second.snapshot, cur)) {
        // An edit that reached a read-only layout: put it back, push nothing.
        it->second.active = false;
        const DisplayProfile before = std::move(it->second.snapshot);
        ApplyProfileAndRestoreSelection(profileIdx, before, selectionZoneId, it->second.widget,
                                        nullptr);
        Editor_RefuseReadOnly(profileIdx, L"commit");
        return;
    }
    if (ProfilesSectionsAllEqual(it->second.snapshot, cur)) {
        // Drag returned to source state — no real mutation. Drop pending without pushing so
        // the user doesn't see a no-op undo entry.
        it->second.active = false;
        return;
    }

    EditCommand cmd;
    cmd.before          = std::move(it->second.snapshot);
    cmd.after           = Persist_CloneProfile(cur);
    cmd.selectionZoneId = selectionZoneId;
    cmd.widgetBefore    = it->second.widget;
    cmd.widgetAfter     = SelectedWidget();
    cmd.windowBefore    = it->second.window;
    cmd.windowAfter     = MainWindowSize();
    cmd.serial          = ++s_serial;
    it->second.active   = false;

    auto& undo = s_undoStacks[name];
    undo.push_back(std::move(cmd));
    if ((int)undo.size() > kMaxUndoDepth) {
        // Bound memory. Drop the oldest. Note: vector::erase(begin()) is
        // O(n), but n ≤ 100 and this fires at most once per gesture —
        // negligible relative to the recompile that just ran.
        undo.erase(undo.begin());
    }
    // A new edit invalidates the redo future — classic stack-machine semantics.
    s_redoStacks[name].clear();
    ++s_version;
}

void Editor_Undo_BeginMany(const std::vector<int>& profileIdxs) {
    s_pendingOthers.clear();
    Editor_Undo_Begin(g_activeProfileIdx);
    for (int idx : profileIdxs) {
        if (idx == g_activeProfileIdx || !ProfileNameAt(idx)) continue;
        s_pendingOthers.emplace_back(g_cfg.profiles[(size_t)idx].name,
                                     Persist_CloneProfile(g_cfg.profiles[(size_t)idx]));
    }
}

void Editor_Undo_CommitMany() {
    const wchar_t* activeName = ProfileNameAt(g_activeProfileIdx);
    auto it = activeName ? s_pending.find(activeName) : s_pending.end();
    if (it == s_pending.end() || !it->second.active) { s_pendingOthers.clear(); return; }
    it->second.active = false;

    EditCommand cmd;
    for (auto& [name, before] : s_pendingOthers) {
        const int idx = ProfileIndexByName(name);
        if (idx < 0 || ProfilesSectionsAllEqual(before, g_cfg.profiles[(size_t)idx])) continue;
        cmd.others.push_back({name, std::move(before), Persist_CloneProfile(g_cfg.profiles[(size_t)idx])});
    }
    s_pendingOthers.clear();
    const DisplayProfile& cur = g_cfg.profiles[(size_t)g_activeProfileIdx];
    if (cmd.others.empty() && ProfilesSectionsAllEqual(it->second.snapshot, cur)) return;

    cmd.before       = std::move(it->second.snapshot);
    cmd.after        = Persist_CloneProfile(cur);
    cmd.widgetBefore = it->second.widget;
    cmd.widgetAfter  = SelectedWidget();
    cmd.windowBefore = it->second.window;
    cmd.windowAfter  = MainWindowSize();
    cmd.serial       = ++s_serial;
    auto& undo = s_undoStacks[activeName];
    undo.push_back(std::move(cmd));
    if ((int)undo.size() > kMaxUndoDepth) undo.erase(undo.begin());
    s_redoStacks[activeName].clear();
    ++s_version;
}

void Editor_Undo_Abort() {
    // Walk all pending entries and clear them. There is normally at most
    // one active pending pre at a time (single drag gesture), but the
    // walk is cheap (≤ profile count) and defensively covers a profile-
    // switch-mid-drag race that would otherwise leak the entry.
    for (auto& kv : s_pending) kv.second.active = false;
}

// ─── Apply / revert ────────────────────────────────────────────────────────

bool Editor_Undo(HWND hwnd) {
    if (!ProfileNameAt(g_activeProfileIdx)) return false;
    const std::wstring name = ProfileNameAt(g_activeProfileIdx);   // copied: the profile is replaced below
    auto itU = s_undoStacks.find(name);
    if (itU == s_undoStacks.end() || itU->second.empty()) return false;

    EditCommand cmd = std::move(itU->second.back());
    itU->second.pop_back();

    // The command itself moves between the stacks: `before` and `after` stay
    // what they were when the edit was made.
    ApplyProfileAndRestoreSelection(g_activeProfileIdx, cmd.before,
                                    cmd.selectionZoneId, cmd.widgetBefore, hwnd,
                                    !SameSize(cmd.windowBefore, cmd.windowAfter),
                                    cmd.windowBefore);
    ++s_version;   // before the other layouts, so a note they leave outlives this step
    ApplyOtherLayouts(cmd, /*toBefore=*/true, hwnd);
    s_redoStacks[name].push_back(std::move(cmd));
    return true;
}

bool Editor_Redo(HWND hwnd) {
    if (!ProfileNameAt(g_activeProfileIdx)) return false;
    const std::wstring name = ProfileNameAt(g_activeProfileIdx);   // copied: the profile is replaced below
    auto itR = s_redoStacks.find(name);
    if (itR == s_redoStacks.end() || itR->second.empty()) return false;

    EditCommand cmd = std::move(itR->second.back());
    itR->second.pop_back();

    ApplyProfileAndRestoreSelection(g_activeProfileIdx, cmd.after,
                                    cmd.selectionZoneId, cmd.widgetAfter, hwnd,
                                    !SameSize(cmd.windowBefore, cmd.windowAfter),
                                    cmd.windowAfter);
    ++s_version;
    ApplyOtherLayouts(cmd, /*toBefore=*/false, hwnd);
    s_undoStacks[name].push_back(std::move(cmd));
    return true;
}

bool Editor_Undo_CanUndo(int profileIdx) {
    const wchar_t* name = ProfileNameAt(profileIdx);
    if (!name) return false;
    auto it = s_undoStacks.find(name);
    return it != s_undoStacks.end() && !it->second.empty();
}

bool Editor_Undo_CanRedo(int profileIdx) {
    const wchar_t* name = ProfileNameAt(profileIdx);
    if (!name) return false;
    auto it = s_redoStacks.find(name);
    return it != s_redoStacks.end() && !it->second.empty();
}

void Editor_Undo_ClearForProfile(int profileIdx) {
    const wchar_t* name = ProfileNameAt(profileIdx);
    if (!name) return;
    s_undoStacks.erase(name);
    s_redoStacks.erase(name);
    auto itP = s_pending.find(name);
    if (itP != s_pending.end()) itP->second.active = false;
    ++s_version;
}

unsigned long long Editor_Undo_Version() { return s_version; }

bool Editor_RefuseReadOnly(int profileIdx, const wchar_t* what) {
    if (profileIdx < 0 || profileIdx >= (int)g_cfg.profiles.size()) return false;
    if (!IsLayoutReadOnly(g_cfg.profiles[(size_t)profileIdx])) return false;
    wchar_t line[160];
    _snwprintf_s(line, _TRUNCATE, L"[editor] read-only refused what=%ls\n", what);
    OutputDebugStringW(line);
    if (Editor_InspectorTraceEnabled()) Editor_InspectorTrace(line);
    return true;
}

unsigned long long Editor_Undo_Mark() { return s_serial; }

void Editor_Undo_DropSince(int profileIdx, unsigned long long mark) {
    const wchar_t* name = ProfileNameAt(profileIdx);
    if (!name) return;
    auto it = s_undoStacks.find(name);
    if (it != s_undoStacks.end()) {
        auto& v = it->second;
        v.erase(std::remove_if(v.begin(), v.end(),
                               [mark](const EditCommand& c) { return c.serial > mark; }), v.end());
    }
    // Putting changes back is a change of its own: there is nothing left to redo.
    s_redoStacks.erase(name);
    ++s_version;
}
