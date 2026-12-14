// ────────────────────────────────────────────────────────────────────────────
// Glazeline — content save orchestration cluster.
//
// Second file in src/content/. Owns the editor-facing pause / resume / save entry points;
// the actual write goes through WriteProfileFile (config_parse.h) and the actual serialize
// goes through SerializeZones (markup_serialize.h). This TU is pure orchestration: it
// touches the content-worker globals via extern and composes published helpers.
//
// Lifecycle contract (U2+ consumption):
//   • First-dirty edit         → Content_PauseWorker()
//   • OK / Save commit         → Content_Save()      (handles pause+write+resume)
//   • Cancel                   → Content_ResumeWorker()
//
//   1. TickContentReload skips pickup while paused (render_layout.cpp).
//   2. Content_PauseWorker drains g_pendingSnap so already-pending stale snapshots can't
//      apply on resume.
//   3. Content_ResumeWorker also drains so any snapshot the worker published WHILE paused
//      doesn't apply post-resume.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <string>
#include <vector>

#include "../scene_types.h"

// Set g_contentWorkerPaused = true and drain any already-pending stale
// snapshot. Idempotent — calling twice is fine. Called on first-dirty in
// the editor (U2+) to declare "I own content.scl now; ignore the worker."
void Content_PauseWorker();

// Drain any snapshot the worker may have published while paused, then
// clear g_contentWorkerPaused and wake the worker so its first post-resume
// poll fires immediately (don't wait the full CONTENT_POLL_MS). Idempotent.
// Called on Cancel (no save), and internally by Content_Save after a
// successful write.
void Content_ResumeWorker();

// Atomic content-write entry point. Orchestrates:
//   1. Content_PauseWorker()           (idempotent — caller may already have paused)
//   2. SerializeZones(zones, header)   (header read from g_contentHeader)
//   3. WriteProfileFile(path, content) (atomic temp-and-rename, UTF-8 no BOM)
//   4. Content_ResumeWorker()          (only on success — failure leaves worker
//                                       paused so caller can retry or explicitly
//                                       resume)
// Returns false on serialize-empty or write-fail; true on success.
bool Content_Save(const wchar_t* path, const std::vector<Zone>& zones);
