# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — Paste with empty clipboard is a no-op.
#
# Tests edge case: dispatching Paste (cmd 35, Ctrl+V) when no prior Copy/Cut has populated
# the clipboard slot must NOT mutate the tree. Editor_PasteFromClipboard self-gates on
# s_clipboard.active.
#
# Trace assertion: paste-noop reason=empty-clipboard fires; no paste kind= trace ever
# fires.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName  = "paste_empty_clipboard_noop"
$tracePath     = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$env:GLAZELINE_HOVER_TRACE = "1"
$env:GLAZELINE_DRAG_TRACE  = "1"
$WM_COMMAND = 0x0111
$CMD_PASTE  = 35

$ctx = Boot-Editor -ProfileName "Nested Sidebar + Dashboard" -TracePath $tracePath
$results = @()

try {
    Start-Sleep -Milliseconds 200

    # Fire Paste without any prior Copy.
    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_PASTE, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 250

    $v1 = Expect-Trace $tracePath 'paste-noop reason=empty-clipboard' "V1"
    $results += $v1

    # V2: NO `paste kind=` trace fired.
    $pasteFired = $false
    foreach ($line in Get-Content $tracePath) {
        if ($line -match 'paste kind=') { $pasteFired = $true; break }
    }
    $v2 = -not $pasteFired
    if ($v2) { Write-Host "  V2 PASS  no 'paste kind=' trace — no mutation" }
    else     { Write-Host "  V2 FAIL  'paste kind=' fired despite empty clipboard" }
    $results += $v2
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
    Remove-Item env:GLAZELINE_DRAG_TRACE  -ErrorAction SilentlyContinue
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$failures = ($results | Where-Object { -not $_ }).Count
if ($failures -eq 0) { Write-Output "  ALL PASS ($($results.Count)/$($results.Count))"; exit 0 }
else                 { Write-Output "  FAIL ($failures/$($results.Count) V-gates failed)"; exit 1 }
