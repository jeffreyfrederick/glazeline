// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor persistence.
//
// Persistence target: one self-contained JSON file per profile under
// profiles/<slug>.json. Save writes the file atomically (tmp + rename via
// SerializeProfileToFile + WriteProfileFile). Dirty-check uses a single
// baseline — the loaded-state snapshot taken at boot — so the on-disk
// state, in-memory state, and baseline all converge after a save (the
// post-save round-trip re-parses the file so EmitNumberF's %g truncation
// doesn't leave dirty-check false-positives).
//
// Threading: UI thread only. The baseline snapshot is taken once at
// startup; dirty checks are pure reads of g_cfg vs the baseline; the save
// path writes a profile file atomically. No locks needed — the content
// worker (only other thread) doesn't touch g_cfg or the baseline.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <string>
#include <vector>

struct AppConfig;
struct DisplayProfile;
struct LayoutChild;

// ─── Lifecycle ─────────────────────────────────────────────────────────────
// Capture the loaded baseline at startup, AFTER LoadProfilesFromDirectory
// has populated cfg.profiles[] from the on-disk profile files. The snapshot
// is the diff target for dirty-checks AND the revert target for Discard.
// Single source of truth for "what's on disk for each profile right now."
// Idempotent — re-calling replaces the snapshot.
void Persist_SnapshotLoadedBaseline(const AppConfig& cfg);

// ─── Public clone helper (shared with editor_undo TU) ──────────────────────
// Deep-clone a DisplayProfile, including the recursive unique_ptr nested
// layout tree + the unique_ptr-held effects/animation-override maps. Single
// source of truth for "what is a deep profile clone" — persistence (baseline
// snapshot, discard revert) and undo (memento stack) both route through it.
DisplayProfile Persist_CloneProfile(const DisplayProfile& src);

// ─── Public clone helper (LayoutChild — shared with clipboard) ─────────────
// Deep-clone a single LayoutChild, including its recursive nested
// unique_ptr<ProfileLayout> subtree. Same primitive Persist_CloneProfile
// uses internally for the layout tree; exposed publicly so the editor's
// clipboard (copy/paste) can reuse it without re-implementing the recursive
// clone. Three consumers: undo (whole-profile snapshot via
// Persist_CloneProfile), baseline snapshot (via the same), clipboard
// (single-node copy).
LayoutChild Persist_CloneLayoutChild(const LayoutChild& src);

// ─── Per-profile dirty queries ─────────────────────────────────────────────
// "Dirty" means: at least one overridable section of g_cfg.profiles[idx]
// differs from the loaded baseline (post-bootstrap, post-override-apply).
// Save clears dirty; Discard clears dirty. Returns false for invalid
// indices and (defensively) when the baseline snapshot hasn't been taken.
bool                       Persist_IsProfileDirty(int idx);
int                        Persist_DirtyCount();
std::vector<std::wstring>  Persist_DirtyProfileNames();

// ─── Save / discard ────────────────────────────────────────────────────────
// Serialize idx as a self-contained profile document via
// SerializeProfileToFile, write it atomically to profiles/<slug>.json
// (tmp + rename), re-parse it back into g_cfg.profiles[idx] for precision
// round-trip, refresh the baseline snapshot, and re-run
// ApplyFullLayoutPipeline so any %g-emit drift propagates to the renderer.
// Returns true on successful save attempt, false on invalid idx.
bool Persist_SaveProfile(int idx);

// Save every dirty profile. Single SaveUserSettings call at the end; one
// ApplyFullLayoutPipeline at the end. Returns count of profiles touched.
int  Persist_SaveAll();

// Restore g_cfg.profiles[idx] from the baseline snapshot. After discard,
// the profile is clean (matches what's on disk). Re-runs the layout
// pipeline if idx == g_activeProfileIdx so the canvas reflects the
// reverted state immediately. Returns true when discard was applied.
bool Persist_DiscardProfile(int idx);

// Discard every dirty profile. Returns count of profiles reverted.
int  Persist_DiscardAll();

// ─── Changed on disk ───────────────────────────────────────────────────────
// True when layout idx's file was changed (or removed) by something else since the editor
// loaded or last saved it. The file's last-write time and size are recorded at load
// (Persist_SnapshotLoadedBaseline) and after each save. A layout never saved has no file
// and is never "changed". Layout files are not reloaded while the editor runs, so an edit
// to such a layout would overwrite the outside change; callers that touch several layouts
// at once (Apply to all layouts) leave these out.
bool Persist_FileChangedOnDisk(int idx);

// ─── Concurrency-notes policy helper ───────────────────────────────────────
// Returns true when any profile is dirty.
bool Persist_BlockExternalReload();
void Persist_EmitExternalReloadSuppressedWarning(const wchar_t* reloadSrc);
