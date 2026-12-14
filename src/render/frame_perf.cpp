// ────────────────────────────────────────────────────────────────────────────
// Glazeline — per-frame render-path instrumentation (storage).
//
// Single-instance definition of g_fp. The header is the entire public surface; this TU
// exists solely so the symbol has one definition.
//
// extracted from main.cpp (where g_fp lived as `static FramePerf g_fp;` until it needed
// external linkage so the render_brushes TU could instrument itself).
// ────────────────────────────────────────────────────────────────────────────

#include "frame_perf.h"

FramePerf g_fp;
