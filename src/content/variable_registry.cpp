// ────────────────────────────────────────────────────────────────────────────
// Glazeline — variable values registry (implementation).
//
// See variable_registry.h for the cluster's role and threading contract. This TU owns the
// file-local g_variableValues map; consumers reach it only through ResolveVariable (so the
// registry's storage can change shape later — e.g. namespace-routed sources per Q2
// future-extension — without breaking every call site).
// ────────────────────────────────────────────────────────────────────────────

#include "variable_registry.h"

#include "../render/render_layout.h"   // ApplyFullLayoutPipeline (Q4 + reapply hook)

namespace {

// Render-thread-exclusive. Written by ApplyValuesSnapshot, read by
// ResolveVariable (called from PostProcessVariableElement during shape).
// Pre-startup-seed this is empty; first synchronous ApplyValuesSnapshot in
// WinMain populates it before the first ApplyFullLayoutPipeline.
std::map<std::wstring, std::wstring> g_variableValues;

}  // namespace

const std::wstring* ResolveVariable(const std::wstring& tokenId)
{
    auto it = g_variableValues.find(tokenId);
    if (it == g_variableValues.end()) return nullptr;
    return &it->second;
}

std::vector<std::wstring> VariableTokens()
{
    std::vector<std::wstring> out;
    for (const auto& entry : g_variableValues) out.push_back(entry.first);
    return out;
}

void SeedVariableValues(std::map<std::wstring, std::wstring> snap)
{
    g_variableValues = std::move(snap);
}

void ApplyValuesSnapshot(std::map<std::wstring, std::wstring> snap)
{
    g_variableValues = std::move(snap);
    // Re-run the full pipeline so PostProcessVariableElement re-resolves every Variable's
    // text against the new registry. The compile / rebuild / metrics steps no-op-or-fast
    // when their inputs haven't changed; the shape pass is what actually consumes the new
    // values. Using the published pipeline hook keeps E2 on the same reapply path content
    // snapshots use — one instrumentation surface, one set of timing counters.
    ApplyFullLayoutPipeline();
}
