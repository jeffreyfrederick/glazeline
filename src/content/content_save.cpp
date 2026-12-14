// ────────────────────────────────────────────────────────────────────────────
// Glazeline — content save orchestration (implementation).
//
// See content_save.h for the cluster's role and the three race fixes this
// TU coordinates.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>

#include "content_save.h"

#include "../scene_types.h"                  // ContentSnapshot
#include "../config/config_parse.h"          // WriteProfileFile
#include "../markup/markup_serialize.h"      // SerializeZones

// ─── Externs into main.cpp (the worker's owning TU) ──────────────────────
// Same precedent ass render_layout.cpp — main.cpp owns the storage; consumer TUs reach
// state via local extern rather than promoting infrastructure globals to a shared header.
extern std::atomic<bool>                       g_contentWorkerPaused;
extern std::mutex                              g_pendingMu;
extern std::optional<ContentSnapshot>          g_pendingSnap;
extern std::mutex                              g_workerCvMu;
extern std::condition_variable                 g_workerCv;
extern std::wstring                            g_contentHeader;

// ─── Pause / resume primitives ───────────────────────────────────────────

void Content_PauseWorker()
{
    g_contentWorkerPaused.store(true, std::memory_order_release);
    // Race-2 mitigation: drain any snapshot the worker published before
    // pause flipped. Without this drain, a TickContentReload that runs
    // before the editor's first mutation could apply the stale (pre-edit)
    // content snapshot and the editor's first edit would diff against the
    // wrong baseline. Idempotent — empty optional reset is a no-op.
    std::lock_guard<std::mutex> lk(g_pendingMu);
    g_pendingSnap.reset();
}

void Content_ResumeWorker()
{
    // Race-1 + 2 mitigation: drain BEFORE clearing the pause flag. While
    // paused, the worker may have published one or more snapshots into
    // g_pendingSnap (each publish overwrites the previous via optional
    // assignment). Those snapshots are stale relative to the editor's
    // post-save in-memory state and MUST NOT apply on the next
    // TickContentReload. The pause flag's drop happens after the drain
    // so there's no window where TickContentReload sees both
    // "unpaused" AND "pending snapshot present".
    {
        std::lock_guard<std::mutex> lk(g_pendingMu);
        g_pendingSnap.reset();
    }
    g_contentWorkerPaused.store(false, std::memory_order_release);
    // Wake the worker so its first post-resume poll happens promptly.
    // Without notify, the worker would sleep on its condvar for up to
    // CONTENT_POLL_MS (400ms) before noticing the unpaused state. The
    // notify is harmless if the worker is currently between cycles.
    g_workerCv.notify_all();
}

// ─── Save (pause + serialize + write + resume) ───────────────────────────

bool Content_Save(const wchar_t* path, const std::vector<Zone>& zones)
{
    if (!path || !*path) return false;
    // Pause is idempotent — caller may have already set this on first-dirty,
    // or this may be the only set. Either way the worker's contributions are
    // safely fenced for the duration of the write.
    Content_PauseWorker();

    const std::wstring content = SerializeZones(zones, g_contentHeader);
    if (content.empty()) {
        // Defensive: an empty serialization is almost certainly a logic
        // error (zero zones + empty header). Leave worker paused so the
        // caller can investigate; explicit resume by the caller if needed.
        OutputDebugStringW(L"[glazeline] Content_Save: refusing to write empty serialization\n");
        return false;
    }

    // Keep the previous file. The save rewrites the whole document, so anything
    // the parser skipped (unknown tags, comments between zones) survives only here.
    CopyFileW(path, (std::wstring(path) + L".bak").c_str(), FALSE);

    if (!WriteProfileFile(path, content)) {
        // Write failed — leave worker paused so the caller can retry the
        // save without losing edit state. The caller decides whether to
        // call Content_ResumeWorker (abandoning the save) or retry.
        return false;
    }

    Content_ResumeWorker();
    return true;
}
