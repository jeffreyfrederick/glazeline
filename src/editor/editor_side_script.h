#pragma once
// ────────────────────────────────────────────────────────────────────────────
// Side-drag script: a test run of side drags with no window.
//
//   glazeline.exe --side-drag-script <list file> --side-drag-out <folder>
//
// Off unless both options are given. Each line of the list is one step, fields split by
// tabs (blank lines and lines starting with # are skipped):
//   layout <name>                          make that layout the active one
//   drag   <item> <side> <inset> <move>    press <inset> px inside <side> of <item> (minus:
//                                          outside it), half way along, and drag <move> px
//                                          outward (minus: inward); item is rN (the Nth
//                                          layout rect, r0 the strip), brand or clock
//   undo                                   the editor's Undo
// Every step goes through the editor's own code: the handle press, the drag and its end
// (Editor_PressResizeHandle / Editor_SideDragMove / Editor_SideDragEnd: the side rules,
// the strip and widget paths, the layout pass, the undo stack) and Editor_Undo.
//
// After every step, the folder gets NNNN.json (the active layout as Save writes it) and
// NNNN.txt (what the step did, then every rect in canvas px). Nothing else is written.
// The run refuses (exit 2) unless the data folder is a copy (GLAZELINE_DATA_DIR set, not
// the assets folder) and the output folder is outside both the assets and data folders.
// Exit 0 when every step ran, 3 when a step could not run (an unknown layout or item, a
// file not written).
// ────────────────────────────────────────────────────────────────────────────

#include <string>

// The options, from the command line: false when the run is off (neither option given).
bool SideScript_ReadArgs(std::wstring& script, std::wstring& outDir);

// Runs the list against the loaded layouts. assetsDir / dataDir end in a backslash.
int SideScript_Run(const std::wstring& script, const std::wstring& outDir,
                   const std::wstring& assetsDir, const std::wstring& dataDir);
