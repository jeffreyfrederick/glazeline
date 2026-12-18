// ────────────────────────────────────────────────────────────────────────────
// Glazeline — variable values registry.
//
// First file in the new src/content/cluster (Call 2 from E2's audit: registry is runtime
// data, not parsing, and belongs in its own domain alongside future E3 serializer + U1-U3
// modal state). Owns:
//
//   • The runtime-mutable token → value registry (file-local std::map in the .cpp —
//     consumers reach it only via ResolveVariable).
//   • The resolver function ResolveVariable(tokenId).
//   • The snapshot apply entry point ApplyValuesSnapshot — swaps the map atomically on the
//     render thread, then triggers ApplyFullLayoutPipeline so Variable elements re-resolve
//     to the new values.
//
// The PARSER for values.gzl lives in markup_compile.{h,cpp} (ParseValuesGzl) — it reuses
// MParseMarkup and stays next to its sibling content parser. This TU calls ParseValuesGzl
// but never duplicates its primitives.
//
// Threading: g_variableValues is RENDER-THREAD-EXCLUSIVE. The values worker publishes its
// parsed map to g_valuesPendingSnap (mutex-guarded slot in main.cpp, mirror of
// g_pendingSnap); TickValuesReload picks up under that mutex and calls ApplyValuesSnapshot,
// which mutates g_variableValues on the render thread between PostProcessGroups runs. No
// cross-thread reads of the map itself.
//
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <map>
#include <string>
#include <vector>

// Resolve a dotted-path binding to its current value. Returns nullptr when
// the binding is absent from the registry; callers render "@tokenId" as the
// visible fallback. The pointer is borrowed from the registry's storage and
// is valid only until the next ApplyValuesSnapshot or SeedVariableValues
// call — render-thread-exclusive callers (the shape pass) hold it
// transiently for one resolve.
const std::wstring* ResolveVariable(const std::wstring& tokenId);

// Every token that currently has a value, sorted by name.
std::vector<std::wstring> VariableTokens();

// Seed the registry with the snapshot but do NOT trigger the layout pipeline. Used at
// startup: WinMain calls this BEFORE the first ApplyFullLayoutPipeline so the initial shape
// pass sees on-disk values instead of falling through to "@tokenId" for ~400ms. Without it
// the values worker's first poll cycle would be the first frame with resolved values —
// visible UX flicker. (E2 init-order invariant, the analog to E1's keepalive-cache trap.)
void SeedVariableValues(std::map<std::wstring, std::wstring> snap);

// Pickup-side entry: swap registry + run ApplyFullLayoutPipeline so
// Variable elements re-resolve to the new values. Called from
// TickValuesReload after the worker hands off a pending snapshot. NOT
// safe to call before the initial pipeline run (use SeedVariableValues
// for that path).
void ApplyValuesSnapshot(std::map<std::wstring, std::wstring> snap);
