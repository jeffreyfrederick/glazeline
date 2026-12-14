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

#include <map>
#include <string>
#include <vector>

#include "editor_undo.h"
#include "editor_persist.h"               // Persist_CloneProfile
#include "editor_input.h"                // g_editorSelectIdx, g_editorSelectT
#include "../app_config.h"               // AppConfig
#include "../scene_types.h"              // DisplayProfile, LayoutDebugRect
#include "../config/config_parse.h"      // ProfilesSectionsAllEqual

// ─── Externs from main.cpp ─────────────────────────────────────────────────
extern AppConfig g_cfg;
extern int       g_activeProfileIdx;

// Pipeline reapply lives in render_layout (called from elsewhere via the
// editor_persist forward decl; we use the same pattern).
void ApplyFullLayoutPipeline();
void RefreshActiveProfileResources(HWND hwnd);   // main.cpp

// ─── File-static state ─────────────────────────────────────────────────────
namespace {

constexpr int kMaxUndoDepth = 100;

struct EditCommand {
    DisplayProfile before;
    DisplayProfile after;
    std::wstring   selectionZoneId;   // restored on Undo/Redo when non-empty
};

struct PendingPre {
    DisplayProfile snapshot;
    bool           active = false;
};

// Keyed by profile name (std::wstring) — survives layout mutations because
// profile name is not part of the edit surface. (Renaming a profile is not
// an in-editor operation; profile names only change via config.json edit.)
std::map<std::wstring, PendingPre>               s_pending;
std::map<std::wstring, std::vector<EditCommand>> s_undoStacks;
std::map<std::wstring, std::vector<EditCommand>> s_redoStacks;

const wchar_t* ProfileNameAt(int idx) {
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return nullptr;
    return g_cfg.profiles[(size_t)idx].name.c_str();
}

// Reassign g_cfg.profiles[idx] to a fresh clone, run the pipeline, restore
// selection by zoneId. Used by both Undo and Redo.
void ApplyProfileAndRestoreSelection(int idx,
                                     const DisplayProfile& target,
                                     const std::wstring& selectionZoneId,
                                     HWND hwnd)
{
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return;
    g_cfg.profiles[(size_t)idx] = Persist_CloneProfile(target);
    if (idx == g_activeProfileIdx) {
        // The edit may have changed the canvas size, not just its contents.
        RefreshActiveProfileResources(hwnd);
        ApplyFullLayoutPipeline();
        if (!selectionZoneId.empty()) {
            DisplayProfile& p = g_cfg.profiles[(size_t)idx];
            for (int i = 0; i < (int)p.debugRects.size(); ++i) {
                if (p.debugRects[(size_t)i].zoneId == selectionZoneId) {
                    g_editorSelectIdx = i;
                    g_editorSelectT   = 1.0f;   // skip the fade-in flash
                    break;
                }
            }
        }
    }
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
}

}  // anonymous namespace

// ─── Begin / Commit / Abort ────────────────────────────────────────────────

void Editor_Undo_Begin(int profileIdx) {
    const wchar_t* name = ProfileNameAt(profileIdx);
    if (!name) return;
    PendingPre& slot = s_pending[name];
    slot.snapshot = Persist_CloneProfile(g_cfg.profiles[(size_t)profileIdx]);
    slot.active   = true;
}

void Editor_Undo_Commit(int profileIdx, const std::wstring& selectionZoneId) {
    const wchar_t* name = ProfileNameAt(profileIdx);
    if (!name) return;
    auto it = s_pending.find(name);
    if (it == s_pending.end() || !it->second.active) return;

    const DisplayProfile& cur = g_cfg.profiles[(size_t)profileIdx];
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
                                    cmd.selectionZoneId, hwnd);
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
                                    cmd.selectionZoneId, hwnd);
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
}
