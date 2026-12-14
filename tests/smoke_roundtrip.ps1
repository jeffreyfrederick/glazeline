# ───────────────────────────────────────────────────────────────────────────
# E3 SMOKE GATE -- content-serializer round-trip + idempotence.
#
# Boots glazeline.exe with GLAZELINE_CONTENT_ROUNDTRIP=1 (one-shot early-exit gate -- no
# window, no message loop). The gate inside the exe exercises the serializer's two
# load-bearing properties end-to-end:
#
#   G1 (round-trip equivalence): parse(serialize(parse(content.scl)))
#                                produces a Zone tree equivalent to
#                                parse(content.scl), AND the captured
#                                header matches verbatim.
#
#   G2 (idempotence):            serialize round 2 == serialize round 1
#                                byte-for-byte. A second editor save
#                                produces zero diff against the first.
#
# Exit codes:
#   0  PASS (both gates green)
#   3  G1 mismatch (round-trip equivalence violated)
#   4  G2 mismatch (idempotence byte-diff between serializations)
#   5  setup failure (can't open content.scl, can't write temp file)
#
# The gate intentionally leaves fixtures/data/_roundtrip_tmp.scl behind on success for
# visual inspection (format / CRLF / indent / attribute order / preserved header). Add it
# to .gitignore if you commit.
#
# USAGE:
#   ./smoke_roundtrip.ps1          # run the gate, report PASS/FAIL
#
# No baselines (unlike smoke_dump.ps1) -- the gate's correctness is entirely determined by
# the internal G1/G2 checks.
# ───────────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
$env:GLAZELINE_DATA_DIR = Join-Path $PSScriptRoot "fixtures\data"
$here = $PSScriptRoot
$exe  = (Resolve-Path (Join-Path $here "..\build\glazeline.exe")).Path

if (-not (Test-Path $exe)) {
    Write-Output "FAIL: glazeline.exe not found (run build.bat first)"
    exit 2
}

$env:GLAZELINE_CONTENT_ROUNDTRIP = "1"
try {
    & $exe | Out-Null
    $exitCode = $LASTEXITCODE
} finally {
    Remove-Item env:GLAZELINE_CONTENT_ROUNDTRIP -ErrorAction SilentlyContinue
}

switch ($exitCode) {
    0 { Write-Output "PASS: content roundtrip -- G1 (equivalence) + G2 (idempotence) green"; exit 0 }
    3 { Write-Output "FAIL: G1 round-trip mismatch -- serializer broke parse equivalence"; exit 1 }
    4 { Write-Output "FAIL: G2 idempotence -- second serialization differs from first"; exit 1 }
    5 { Write-Output "FAIL: setup -- cannot open content.scl or write temp file"; exit 2 }
    default { Write-Output "FAIL: unexpected exit code $exitCode"; exit 2 }
}
