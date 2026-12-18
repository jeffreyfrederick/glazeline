// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor undo / redo.
//
// Per-profile undo/redo stack for in-editor edits. Memento-style: each command is a
// (before, after) pair of cloned DisplayProfile snapshots stored against the profile's
// name. Apply / revert do `g_cfg.profiles[idx] = clone(after_or_before);
// ApplyFullLayoutPipeline();` — mirrors the mechanic Persist_DiscardProfile already uses to
// restore from canonical.
//
// Why memento, not per-op inverse commands:
//
//   • Six structurally different mutations (within-container reorder, cross-container
//     reshape with Grid auto-grow, container drag, resize with prev-sibling split-pane
//     co-mutation, manual-coord free-drag, future Inspector edits) all collapse to one
//     command type.
//   • Memory is trivial: ~200 B per zone × ~10 zones + ProfileLayout tree ≈ a few KB per
//     snapshot. The 100-entry per-profile cap is well under 1 MB even for the largest
//     profile.
//
// Ownership invariants (held alongside drafts):
//
//   • Invariant 8 (editor overlay-only): undo/redo writes only into `g_cfg.profiles[idx]`
//     and runs the existing ApplyFullLayoutPipeline. The renderer keeps reading `g_cfg`
//     like always. Runtime builds are unchanged — no editor TU code runs there. Dumps stay
//     byte-identical to runtime-only output.
//   • Invariant 9 (drafts are explicit): undo/redo never writes `settings.json` and never
//     mutates the canonical snapshot or the last-saved-override map. Stack state lives
//     entirely in editor_undo's file-static slots. Save / Discard clear the per-profile
//     stack because they redefine the on-disk baseline that "dirty" diffs against — a stale
//     undo entry from before the save would let the user "undo past the save," which
//     contradicts document-app semantics.
//   • Editor-as-overlay: content keeps cycling through every undo/redo.
//     ApplyFullLayoutPipeline rebuilds debugRects only; it does not replace Zone runtime
//     state, so carousel timers, scroll positions, sync_group followers all persist.
//
// Gesture granularity: one drag gesture = one undo entry. Begin captures the pre-snapshot
// at drag-mode entry (the LBDOWN→threshold-crossed transition for reorder/free-drag, or the
// LBDOWN-on-handle moment for resize). Commit fires at LBUP after the mutation has fully
// landed and pushes (pre, current-clone) onto the stack. If pre == current (the user
// dragged but landed back on the source state), Commit drops the pending snapshot and the
// stack is untouched — no spurious entries.
//
// Threading: UI thread only. The content worker (the only other thread) never touches g_cfg
// or the editor TUs.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <string>
#include <vector>

struct AppConfig;

// ─── Two-phase capture (drag gesture / future Inspector commit) ────────────
// Begin captures `g_cfg.profiles[idx]` as a "pending pre" snapshot keyed by
// the profile's name (so a profile-switch during a drag, while no real
// caller does that today, would not mis-attribute the commit). A second
// Begin replaces the previous pending snapshot — the contract is "at most
// one pending pre per session."
//
// Idempotent against invalid idx / no active editor session.
void Editor_Undo_Begin(int profileIdx);

// Diff current g_cfg.profiles[idx] against the pending pre. If they
// differ, push the (pre, current-clone) pair onto profile's undo stack and
// clear that profile's redo stack. If they match exactly (drag returned to
// source state), discard pending without pushing. Either way, pending is
// cleared.
//
// `selectionZoneId` — best-effort zoneId of the selected zone at commit
// time, so Undo/Redo can restore selection by zoneId match after the
// post-revert recompile rebuilds debugRects. Empty string OK; container
// selections (which have no zoneId) clear on undo/redo, matching the
// existing post-recompile invalidation contract.
//
// The selected widget (brand / clock) is kept too: the one selected at Begin is selected
// again by Undo, the one selected at Commit by Redo (when the layout then shows it).
void Editor_Undo_Commit(int profileIdx, const std::wstring& selectionZoneId);

// Discard the pending pre without pushing. Called from every drag-cancel
// chokepoint (Editor_CancelDrag + the WM_CAPTURECHANGED resize cancel
// branch + Editor_CommitDrag's early-bail guards). Idempotent: a no-op
// when no pre is pending.
void Editor_Undo_Abort();

// ─── One step over several layouts (Apply to all layouts) ──────────────────
// BeginMany captures each listed layout (the active one is always included). The caller then
// changes them; CommitMany pushes ONE step on the active layout's stack that holds the active
// layout's before and after, plus the before and after of every other listed layout that
// changed. Undo (from the active layout) puts each of them back, Redo applies them again. A
// layout changed in the meantime (edited after a switch, saved over, discarded) is not
// touched by that Undo or Redo: it keeps what it has, and the status line names it. Nothing
// is pushed when no layout changed.
void Editor_Undo_BeginMany(const std::vector<int>& profileIdxs);
void Editor_Undo_CommitMany();

// ─── Apply / revert ────────────────────────────────────────────────────────
// Pop the top of profile idx's undo stack, push it onto the redo stack
// (with the current state as the redo "after"), and assign the popped
// "before" into g_cfg.profiles[idx]. Runs ApplyFullLayoutPipeline so the
// editor canvas reflects the reverted state immediately. Restores
// selection by zoneId match against the rebuilt debugRects when the
// command captured a selectionZoneId.
//
// Returns true when an entry was applied; false when the stack was empty
// or idx was invalid.
bool Editor_Undo(HWND hwnd);
bool Editor_Redo(HWND hwnd);

// Cheap predicates for chrome that wants to surface "Undo / Redo
// available" affordances (e.g., future toolbar buttons). Currently
// unused — the keyboard accelerators are the only entry point — but
// declared here so the surface is in one place.
bool Editor_Undo_CanUndo(int profileIdx);
bool Editor_Undo_CanRedo(int profileIdx);

// A number that changes whenever any layout's history does: a step pushed (Commit), Undo,
// Redo, a clear or a drop. Lets a note tied to one step (Editor_Widget_StripNote)
// go away at the next change.
unsigned long long Editor_Undo_Version();

// ─── Read-only layouts ─────────────────────────────────────────────────────
// A layout that can't be saved (IsLayoutReadOnly: an older file whose layout section can't
// be read) takes no edits. Returns true, with a trace line, when profile idx is one; the
// caller then changes nothing. Commit is the backstop for every other edit: on a read-only
// layout it puts the snapshot taken at Begin back and pushes nothing.
bool Editor_RefuseReadOnly(int profileIdx, const wchar_t* what);

// ─── Clear (called from drafts on save / discard) ──────────────────────────
// Drop profile idx's undo + redo stacks AND any pending pre. Save and Discard both call
// this:
//   • Save: the on-disk baseline shifts to the just-saved state, so the diff target for
//     "dirty" changes. An undo entry from before the save would let Ctrl+Z restore a state
//     that's no longer on disk; consistent with document-app convention, Save clears
//     history.
//   • Discard: the user asked for "throw all my edits away" — that includes the undo/redo
//     history of the discarded edits.
void Editor_Undo_ClearForProfile(int profileIdx);

// ─── Marks (Content mode's Discard / Don't save) ───────────────────────────
// A mark names "the history as it is now". Dropping since a mark removes every undo step
// pushed after it, so the history reads as if those steps never happened, and empties the
// redo stack. Used when Content mode puts its Timing changes back: the steps it made go
// with them.
unsigned long long Editor_Undo_Mark();
void               Editor_Undo_DropSince(int profileIdx, unsigned long long mark);
