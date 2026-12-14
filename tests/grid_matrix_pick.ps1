# ──────────────────────────────────────────────────────────────────────
# SMOKE GATE — GRID matrix hover-preview + click-commit.
#
# Validates the reworked interaction on the 12×10 dot matrix:
#   • HOVER (WM_MOUSEMOVE inside the matrix, no button held) → publishes corner-to-cursor
#     preview region. Trace: matrix-hover cols=R rows=C.
#   • CLICK (LBDOWN inside the matrix on cell R,C): feasible    → COMMIT rows + cols
#     atomically (matrix-commit). orphaning   → REFUSE-WITH-FLASH on GridMatrix
#     (matrix-refuse).
#   • MOUSE-LEAVE (cursor exits matrix bounds) → hover clears (matrix-hover-clear); no
#     commit, no flash.
#
# V-GATES:
#   V1 — hover + click commit. Hover over cell (3,2) → matrix-hover
#        cols=4 rows=3. Single click at the same cell → matrix-commit
#        cols=4 rows=3 noop=0 (Dashboard 2x2: 2×2 → 4×3; capacity 12 ≥
#        4 children → no orphan).
#   V2 — mouse-leave reverts to idle. After V1, hover over cell (1,1),
#        then move cursor 200 px past the matrix's bottom-right →
#        matrix-hover-clear. No new matrix-commit emits (verified by
#        refuting any commit-trace appended after the V2 marker).
#   V3 — click-orphan refuse. From the V1 state (4×3, 4 children),
#        click cell (0,0) — picked = (1,1), capacity 1 < 4 used cells
#        = orphan → matrix-refuse reason=orphan cols=1 rows=1; the
#        grid stays at 4×3.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "grid_matrix_pick"
$tracePath    = Join-Path $PSScriptRoot "_runs\$scenarioName.log"

$env:GLAZELINE_HOVER_TRACE = "1"
$ctx = Boot-Editor -ProfileName "Dashboard 2x2" -TracePath $tracePath
$results = @()

# Helper: read the latest matrix-rect line from the trace.
function Get-MatrixRect {
    param([string]$TracePath)
    if (-not (Test-Path $TracePath)) { return $null }
    $latest = $null
    $pattern = 'matrix-rect profile=\d+ x=(\d+) y=(\d+) w=(\d+) h=(\d+) pitchX=(\d+) pitchY=(\d+) maxCols=(\d+) maxRows=(\d+)'
    foreach ($line in Get-Content $TracePath) {
        if ($line -match $pattern) {
            $latest = @{
                X=[int]$Matches[1]; Y=[int]$Matches[2]
                W=[int]$Matches[3]; H=[int]$Matches[4]
                PitchX=[int]$Matches[5]; PitchY=[int]$Matches[6]
                MaxCols=[int]$Matches[7]; MaxRows=[int]$Matches[8]
            }
        }
    }
    return $latest
}

# Compute the client-space center of a (col, row) cell — 0-indexed cell
# coords, so cell (0,0) is the top-left dot.
function Get-CellCenter {
    param($Matrix, [int]$Col, [int]$Row)
    # Cell origin = matrix origin + cell-index × pitch. Center is half a
    # "dot" past that — pitch − gap = dot size (dot=14, gap=3).
    $dotSize = $Matrix.PitchX - 3
    return @{
        X = $Matrix.X + [int]($Col * $Matrix.PitchX) + [int]($dotSize / 2)
        Y = $Matrix.Y + [int]($Row * $Matrix.PitchY) + [int]($dotSize / 2)
    }
}

# Post a passive WM_MOUSEMOVE (no button held) at the given cell center.
# Drives hover state without arming any drag/click.
function Hover-Cell {
    param([IntPtr]$Hwnd, $Matrix, [int]$Col, [int]$Row)
    $p = Get-CellCenter -Matrix $Matrix -Col $Col -Row $Row
    $lp = [IntPtr](($p.Y -shl 16) -bor ($p.X -band 0xFFFF))
    # wParam=0 → no mouse buttons / modifiers down. Distinguishes
    # from a drag-move.
    [SmokeP]::PostMessageW($Hwnd, $script:WM_MOUSEMOVE, [IntPtr]0, $lp) | Out-Null
    Start-Sleep -Milliseconds 120
}

# Post a single WM_MOUSEMOVE far outside the matrix bounds.
function Hover-Outside {
    param([IntPtr]$Hwnd, $Matrix)
    $outX = $Matrix.X + $Matrix.W + 100
    $outY = $Matrix.Y + $Matrix.H + 200
    $lp = [IntPtr](($outY -shl 16) -bor ($outX -band 0xFFFF))
    [SmokeP]::PostMessageW($Hwnd, $script:WM_MOUSEMOVE, [IntPtr]0, $lp) | Out-Null
    Start-Sleep -Milliseconds 120
}

# Click a specific cell (LBDOWN + LBUP). Posts a passive mouse-move
# first so the hover state matches the click target (mirrors real-user
# cursor motion that delivers a WM_MOUSEMOVE before LBDOWN).
function Click-Cell {
    param([IntPtr]$Hwnd, $Matrix, [int]$Col, [int]$Row)
    Hover-Cell -Hwnd $Hwnd -Matrix $Matrix -Col $Col -Row $Row
    $p = Get-CellCenter -Matrix $Matrix -Col $Col -Row $Row
    Click-At -Hwnd $Hwnd -X $p.X -Y $p.Y
}

# Refute-Trace helper — passes when the pattern does NOT match any line
# in the trace WITHIN a sliced window (lines added after $StartLineCount).
# Used by V2 to verify no commit appeared during the mouse-leave step.
function Refute-Trace-After {
    param([string]$TracePath, [string]$Pattern, [int]$StartLineCount, [string]$VName)
    if (-not (Test-Path $TracePath)) {
        Write-Host "  ${VName} PASS  /$Pattern/ absent (no trace file)"
        return $true
    }
    $lines = Get-Content $TracePath
    if ($lines.Count -le $StartLineCount) {
        Write-Host "  ${VName} PASS  /$Pattern/ absent (no new lines)"
        return $true
    }
    $slice = $lines[$StartLineCount..($lines.Count - 1)]
    foreach ($l in $slice) {
        if ($l -match $Pattern) {
            Write-Host "  ${VName} FAIL  unexpected /$Pattern/: $l"
            return $false
        }
    }
    Write-Host "  ${VName} PASS  /$Pattern/ absent in window"
    return $true
}

try {
    Start-Sleep -Milliseconds 250

    # Select the root grid container so the GRID inspector section
    # renders and the matrix is visible.
    $tab = $null
    foreach ($line in Get-Content $tracePath) {
        if ($line -match 'tab-rect idx=0 depth=0 isContainer=1 parentIdx=-1 x=(\d+) y=(\d+) w=(\d+) h=(\d+)') {
            $tab = @{ X=[int]$Matches[1]; Y=[int]$Matches[2]; W=[int]$Matches[3]; H=[int]$Matches[4] }
        }
    }
    if ($null -eq $tab) {
        Write-Output "  SETUP FAIL: no root tab-rect"; $results += $false
    } else {
        Click-At -Hwnd $ctx.Hwnd -X ($tab.X + [int]($tab.W/2)) -Y ($tab.Y + [int]($tab.H/2))
        Start-Sleep -Milliseconds 300

        $matrix = Get-MatrixRect -TracePath $tracePath
        if ($null -eq $matrix) {
            Write-Output "  SETUP FAIL: no matrix-rect emit"; $results += $false
        } else {
            # ── V1 — hover + click commit ──
            # Hover cell (3,2) → matrix-hover cols=4 rows=3.
            Hover-Cell -Hwnd $ctx.Hwnd -Matrix $matrix -Col 3 -Row 2
            $v1a = Expect-Trace $tracePath 'matrix-hover cols=4 rows=3' "V1.hover"
            # Click same cell → matrix-commit cols=4 rows=3 noop=0.
            Click-Cell -Hwnd $ctx.Hwnd -Matrix $matrix -Col 3 -Row 2
            $v1b = Expect-Trace $tracePath 'matrix-commit cols=4 rows=3 noop=0' "V1.commit"
            $results += ($v1a -and $v1b)

            # ── V2 — mouse-leave reverts to idle ──
            # Fresh matrix-rect (rebuild may have happened after commit).
            Start-Sleep -Milliseconds 150
            $matrix2 = Get-MatrixRect -TracePath $tracePath
            # Snapshot line count so we can refute new commit-traces
            # added during V2 only.
            $preV2Count = (Get-Content $tracePath).Count
            # Hover an inner cell to publish a fresh hover region.
            Hover-Cell -Hwnd $ctx.Hwnd -Matrix $matrix2 -Col 1 -Row 1
            # Move the cursor far outside the matrix.
            Hover-Outside -Hwnd $ctx.Hwnd -Matrix $matrix2
            $v2a = Expect-Trace $tracePath 'matrix-hover-clear' "V2.clear"
            # No commit during V2.
            $v2b = Refute-Trace-After $tracePath 'matrix-commit ' $preV2Count "V2.no-commit"
            $results += ($v2a -and $v2b)

            # ── V3 — click-orphan refuse ──
            # From the V1 state (4×3, 4 children), click cell (0,0):
            # picked = (1,1), capacity 1 < 4 used cells → orphan.
            Start-Sleep -Milliseconds 150
            $matrix3 = Get-MatrixRect -TracePath $tracePath
            Click-Cell -Hwnd $ctx.Hwnd -Matrix $matrix3 -Col 0 -Row 0
            $v3 = Expect-Trace $tracePath 'matrix-refuse reason=orphan cols=1 rows=1' "V3"
            $results += $v3
        }
    }
}
finally {
    Stop-Editor -Ctx $ctx
    Remove-Item env:GLAZELINE_HOVER_TRACE -ErrorAction SilentlyContinue
}

Write-Output ""
Write-Output "─── SUMMARY ($scenarioName) ───"
$passes = ($results | Where-Object { $_ }).Count
$total  = $results.Count
if ($passes -eq $total) {
    Write-Output "  ALL PASS ($passes/$total)"
    exit 0
} else {
    Write-Output "  FAIL ($($total - $passes)/$total V-gates failed)"
    exit 1
}
