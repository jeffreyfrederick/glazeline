@echo off
REM Glazeline build script. Self-bootstrapping: locates Visual Studio (any edition,
REM including BuildTools, including pre-release) and sets up the x64 toolchain itself.
REM No need to open a "Developer Command Prompt" first.
REM
REM Usage:  build.bat          optimized build  -> build\glazeline.exe
REM         build.bat debug    symbols + asserts -> build\glazeline_debug.exe
setlocal enabledelayedexpansion
cd /d "%~dp0"

set "NAME=glazeline"
set "OBJDIR=build\release"
set "CFLAGS=/O2 /DNDEBUG /MT"
set "LFLAGS="
if /i "%~1"=="debug" (
    set "NAME=glazeline_debug"
    set "OBJDIR=build\debug"
    set "CFLAGS=/Zi /Od /D_DEBUG /MTd /Fdbuild\debug\glazeline_debug.pdb"
    set "LFLAGS=/DEBUG"
)

REM --------------------------------------------------------------------
REM 1. Already in a VS env? Skip setup.
REM --------------------------------------------------------------------
where /q cl.exe
if not errorlevel 1 goto :build

REM --------------------------------------------------------------------
REM 2. Try vswhere first (covers all properly-registered installs).
REM --------------------------------------------------------------------
set "VSINSTALL="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "VSWHERE=%ProgramFiles%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -prerelease -property installationPath`) do (
        set "VSINSTALL=%%i"
    )
)

REM --------------------------------------------------------------------
REM 3. Fallback: scan common install roots for any directory containing
REM    Common7\Tools\VsDevCmd.bat. Catches BuildTools-only installs and
REM    preview / non-standard layouts that vswhere doesn't enumerate.
REM --------------------------------------------------------------------
if not defined VSINSTALL (
    for %%R in (
        "%ProgramFiles%\Microsoft Visual Studio"
        "%ProgramFiles(x86)%\Microsoft Visual Studio"
    ) do (
        if exist "%%~R" (
            for /d %%V in ("%%~R\*") do (
                for /d %%E in ("%%~V\*") do (
                    if exist "%%~E\Common7\Tools\VsDevCmd.bat" (
                        if not defined VSINSTALL set "VSINSTALL=%%~E"
                    )
                )
            )
        )
    )
)

if not defined VSINSTALL (
    echo.
    echo ERROR: Could not locate a Visual Studio install with VsDevCmd.bat.
    echo Install Visual Studio 2019+ or BuildTools ^(workload: Desktop development with C++^).
    echo.
    exit /b 1
)

if not exist "%VSINSTALL%\Common7\Tools\VsDevCmd.bat" (
    echo.
    echo ERROR: VsDevCmd.bat missing under "%VSINSTALL%".
    echo.
    exit /b 1
)

echo Using VS install: %VSINSTALL%
call "%VSINSTALL%\Common7\Tools\VsDevCmd.bat" -arch=x64 -no_logo
if errorlevel 1 (
    echo.
    echo ERROR: VsDevCmd initialization failed.
    echo.
    exit /b 1
)

REM --------------------------------------------------------------------
REM 4. Build.
REM --------------------------------------------------------------------
:build
if not exist "%OBJDIR%" mkdir "%OBJDIR%"

REM Program resources (the app icon and the editor's mark), compiled to a .res that the
REM link step embeds in the exe. rc.exe comes with the Windows SDK set up above.
rc /nologo /fo %OBJDIR%\glazeline.res src\res\glazeline.rc
if errorlevel 1 (
    echo.
    echo Build FAILED: resource compile.
    echo.
    exit /b 1
)

REM /utf-8 tells cl.exe that source files are UTF-8 (otherwise wide-string
REM literals containing em-dash / middle-dot / arrow chars get split into
REM raw UTF-8 bytes and render as mojibake in the overlay).
REM
REM Translation units are listed explicitly — no wildcards, no build
REM generator. Ownership and the compile graph stay grep-discoverable.
REM Add new .cpp files to this list.
REM /Fo: writes per-source .obj files into %OBJDIR%\ (no per-source path).
REM /std:c++20 — required by Clay (src/third_party/clay.h): its element macros
REM use C++20 designated initializers in compound literals. The whole codebase
REM compiles clean at c++20, so the standard is bumped globally rather than
REM isolating the Clay TUs. Only editor panels use Clay.
cl /nologo /MP /EHsc /std:c++20 /utf-8 %CFLAGS% /Fo:%OBJDIR%\ /Fe:build\%NAME%.exe ^
   src\main.cpp ^
   src\config\config_parse.cpp ^
   src\markup\markup_compile.cpp ^
   src\markup\markup_serialize.cpp ^
   src\content\variable_registry.cpp ^
   src\content\content_save.cpp ^
   src\render\frame_perf.cpp ^
   src\render\render_d2d.cpp ^
   src\render\render_brushes.cpp ^
   src\render\render_text.cpp ^
   src\render\render_assets.cpp ^
   src\render\render_layout.cpp ^
   src\layout\layout_compile.cpp ^
   src\editor\editor_theme.cpp ^
   src\editor\editor_pill.cpp ^
   src\editor\editor_surface.cpp ^
   src\editor\editor_controls.cpp ^
   src\editor\editor_left_panel.cpp ^
   src\editor\editor_logo.cpp ^
   src\editor\editor_widgets.cpp ^
   src\editor\editor_structure.cpp ^
   src\editor\editor_field.cpp ^
   src\editor\editor_floating_panel.cpp ^
   src\editor\editor_overlay.cpp ^
   src\editor\editor_chrome.cpp ^
   src\editor\editor_inspector.cpp ^
   src\editor\editor_inspector_pickers.cpp ^
   src\editor\editor_input.cpp ^
   src\editor\editor_persist.cpp ^
   src\editor\editor_undo.cpp ^
   src\editor\editor_side_script.cpp ^
   src\editor\editor_modal.cpp ^
   src\editor\editor_popup.cpp ^
   src\editor\editor_font_picker.cpp ^
   src\editor\editor_content_mode.cpp ^
   src\editor\editor_content_panel.cpp ^
   src\editor\editor_window_chrome.cpp ^
   src\editor\editor_scrollbar.cpp ^
   src\editor\editor_source_card.cpp ^
   src\chrome\chrome_gesture.cpp ^
   src\chrome\editor_clay.cpp ^
   %OBJDIR%\glazeline.res ^
   /link %LFLAGS% /SUBSYSTEM:WINDOWS user32.lib gdi32.lib dwmapi.lib comdlg32.lib shell32.lib

if errorlevel 1 (
    echo.
    echo Build FAILED.
    echo Hint: if you see LNK1104 ^(cannot open file^), close the running Glazeline window first.
    echo.
    exit /b 1
)

echo.
echo Build OK: build\%NAME%.exe
