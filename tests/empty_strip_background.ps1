# ──────────────────────────────────────────────────────────────────────
# An empty strip looks the same in the editor as on its own.
#
# With every zone deleted, the plain strip shows the strip background (the column
# background from colors.json, a gray gradient by default); the editor's canvas must show
# the same, not the editor's black.
#
# Works on a temporary copy of tests/fixtures/data (in tests/_runs) with one layout added:
# "Empty Strip", 960 x 320, a column with no children and no zones, brand and clock hidden.
# Boots the editor with the real placement and Labels off, reads one pixel column down the
# middle of the canvas, leaves the editor (toolbar command 8) and reads the same column of
# the plain strip.
#   B1 — the canvas is drawn at 100% (zoom=1.000 in the strip-size trace), so the two
#        columns line up pixel for pixel.
#   B2 — every row of the editor's column is within LEVEL_TOL of the plain strip's.
#   B3 — the plain strip's column is a gradient, not one flat color (the top row and the
#        darkest row differ by at least GRADIENT_LEVELS), so B2 checks something.
# PNGs go to tests\_runs\empty_strip_background\. Never saves.
# ──────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "_helpers.ps1")

$scenarioName = "empty_strip_background"
$runDir    = Join-Path $PSScriptRoot "_runs\$scenarioName"
$tracePath = Join-Path $runDir "trace.log"
New-Item -ItemType Directory -Force $runDir | Out-Null
$results = @()

$STRIP_W = 960
$STRIP_H = 320
$LEVEL_TOL       = 2
$GRADIENT_LEVELS = 16
$WM_COMMAND      = 0x0111
$CMD_EDITOR      = 8
$SETTLE_MS       = 2500

$tmp = Join-Path $PSScriptRoot "_runs\${scenarioName}_data"
if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
Copy-Item (Join-Path $PSScriptRoot "fixtures\data") $tmp -Recurse
Set-Content (Join-Path $tmp "profiles\empty-strip.json") @"
{
  "name": "Empty Strip",
  "container_width": $STRIP_W,
  "container_height": $STRIP_H,
  "zones": [],
  "profile_layout": { "type": "column", "gap": 4, "children": [] },
  "chrome": { "brand": { "visible": false }, "clock": { "visible": false } }
}
"@ -NoNewline

function Report($ok, $text) {
    Write-Host ("  {0}  {1}" -f ($(if ($ok) {"PASS"} else {"FAIL"})), $text)
    return $ok
}

# One pixel column (client x, rows y0 .. y0+h-1) read from the screen: an int[] of
# brightness (mean of R, G, B). The grab is also saved as a PNG, GRAB_W px wide.
$GRAB_W = 16
function Grab-Column([IntPtr]$hwnd, [int]$x, [int]$y0, [int]$h, [string]$png) {
    $pt = New-Object SmokeP+POINT
    $pt.X = $x; $pt.Y = $y0
    [SmokeP]::ClientToScreen($hwnd, [ref]$pt) | Out-Null
    $bmp = New-Object System.Drawing.Bitmap $GRAB_W, $h
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    try {
        $g.CopyFromScreen($pt.X, $pt.Y, 0, 0, [System.Drawing.Size]::new($GRAB_W, $h))
        $bmp.Save($png, [System.Drawing.Imaging.ImageFormat]::Png)
        $col = New-Object int[] $h
        for ($y = 0; $y -lt $h; ++$y) {
            $c = $bmp.GetPixel(0, $y)
            $col[$y] = [int](($c.R + $c.G + $c.B) / 3)
        }
        return ,$col
    } finally { $g.Dispose(); $bmp.Dispose() }
}

$savedDataDir = $env:GLAZELINE_DATA_DIR
$env:GLAZELINE_DATA_DIR = $tmp
$ctx = $null
try {
    Set-Content (Join-Path $tmp "settings.json") "{`"profile`":`"Empty Strip`"}" -NoNewline
    $ctx = Boot-Editor -ProfileName "Empty Strip" -TracePath $tracePath -WindowW 1920 -WindowH 1000 `
                       -AutoFit -NoOverlay
    $lay = Get-StripLayout -TracePath $tracePath
    $root = $lay.Zones | Where-Object { $_.Idx -eq 0 } | Select-Object -First 1
    if (-not $root) { throw "no root zone-rect in the trace" }
    $results += Report (($lay.Zoom -eq 1.0) -and ($root.W -eq $STRIP_W) -and ($root.H -eq $STRIP_H)) `
        ("B1: zoom {0}, canvas {1} x {2} at ({3},{4})" -f $lay.Zoom, $root.W, $root.H, $root.X, $root.Y)

    $mid = [int]($STRIP_W / 2)
    $edit = Grab-Column $ctx.Hwnd ($root.X + $mid) $root.Y $STRIP_H (Join-Path $runDir "editor.png")

    [SmokeP]::PostMessageW($ctx.Hwnd, $WM_COMMAND, [IntPtr]$CMD_EDITOR, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds $SETTLE_MS   # time: the plain strip settles (no test sync outside the editor)
    $plain = Grab-Column $ctx.Hwnd $mid 0 $STRIP_H (Join-Path $runDir "plain.png")

    $worst = 0; $worstY = -1
    for ($y = 0; $y -lt $STRIP_H; ++$y) {
        $d = [Math]::Abs($edit[$y] - $plain[$y])
        if ($d -gt $worst) { $worst = $d; $worstY = $y }
    }
    $results += Report ($worst -le $LEVEL_TOL) `
        ("B2: largest difference {0} levels at row {1} (editor {2}, plain {3}; editor top {4}, plain top {5})" -f `
            $worst, $worstY, $(if ($worstY -ge 0) { $edit[$worstY] } else { "-" }),
            $(if ($worstY -ge 0) { $plain[$worstY] } else { "-" }), $edit[0], $plain[0])

    $minPlain = ($plain | Measure-Object -Minimum).Minimum
    $results += Report (($plain[0] - $minPlain) -ge $GRADIENT_LEVELS) `
        ("B3: plain strip top {0}, darkest {1}" -f $plain[0], $minPlain)
}
finally {
    if ($ctx) { Stop-Editor -Ctx $ctx }
    $env:GLAZELINE_DATA_DIR = $savedDataDir
}

$passes = ($results | Where-Object { $_ }).Count
if ($passes -eq $results.Count) { Write-Output "PASS: $scenarioName -- $passes/$($results.Count)"; exit 0 }
Write-Output "FAIL: $scenarioName -- $passes/$($results.Count)"; exit 1
