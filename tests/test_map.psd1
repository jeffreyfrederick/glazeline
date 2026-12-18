# Which tests a change needs: source paths -> test tags (run_all_f42.ps1's tag map) and test
# names. Read by `run_all_f42.ps1 -Changed [-Base <ref>]`, which runs exactly the mapped tests
# for the files changed since <ref> (default main), committed or not.
#
# Paths are repo-relative with forward slashes, matched with -like (* also crosses folders).
# A changed file is looked up in this order:
#   Ignore     needs no test (documents, pictures, licenses)
#   Full       can change what any test sees: the whole suite runs
#   Map        every entry whose Paths match adds its Tags and Tests
#   Dump       also runs the layout baselines (smoke_dump.ps1 -Scenario boot_default) and the
#              round trips (smoke_roundtrip, format2_roundtrip); checked alongside Map
# Built in, no entry needed:
#   tests/<name>.ps1          runs that test
#   tests/_<lib>.ps1          runs every test that names the library (dot-sources it)
# A file that matches none of Ignore, Full, Map, Dump or the built-in rules is unmapped: the
# whole suite runs and the runner says which file caused it. Add an entry when that happens.
@{
    Ignore = @(
        '*.md', 'docs/*', '.github/*', '.gitignore', '.gitattributes',
        'LICENSE-*', 'src/res/*.ico', 'assets/icons/*', 'assets/images/*', 'tests/test_map.psd1'
    )

    Full = @(
        'build.bat',
        'src/main.cpp', 'src/app_config.h', 'src/scene_types.h',
        'src/layout/*', 'src/render/*', 'src/chrome/*', 'src/third_party/*',
        # The editor's input routing, frame and shared look reach every editor test.
        'src/editor/editor_input.*', 'src/editor/editor_chrome.*', 'src/editor/editor_constants.h',
        'src/editor/editor_design_system.h', 'src/editor/editor_theme.*', 'src/editor/editor_shell.h',
        'src/editor/editor_viewport.h',
        'tests/_helpers.ps1', 'tests/run_all_f42.ps1', 'tests/fixtures/*',
        'assets/config.json', 'assets/fonts/*', 'assets/content.gzl', 'assets/colors.json'
    )

    Dump = @(
        'src/config/*', 'src/editor/editor_persist.*', 'assets/profiles/*',
        'tests/baselines/*', 'tests/smoke_dump.ps1'
    )

    Map = @(
        @{ Paths = @('src/config/*');                  Tags = @('core', 'layout', 'move'); Tests = @('bg_edge_fade') }
        # colors.json, config.json and the layouts' fonts are read here; a solid column background
        # must still start the strip, and a font or height start-up can't use must name itself.
        @{ Paths = @('src/config/config_parse.*');      Tests = @('solid_column_background', 'layout_text_color',
                                                                 'startup_error_box') }
        # The brand's and the clock's text color: per layout, colors.json the fallback.
        @{ Paths = @('src/editor/editor_inspector.*', 'src/editor/editor_undo.*', 'src/editor/editor_persist.*');
                                                        Tests = @('layout_text_color', 'brand_panel', 'widget_panels', 'clock_colors',
                                                                 'apply_text_color_all') }
        @{ Paths = @('src/content/*', 'src/markup/*');  Tags = @('content');   Tests = @('smoke_roundtrip') }
        @{ Paths = @('src/editor/editor_content_mode.*', 'src/editor/editor_content_panel.*',
                     'src/editor/editor_source_card.*');  Tags = @('content') }
        @{ Paths = @('src/editor/editor_inspector.*');  Tags = @('inspector', 'widget', 'resize', 'grid') }
        @{ Paths = @('src/editor/editor_inspector_pickers.*', 'src/editor/editor_font_picker.*');
                                                        Tags = @('picker', 'inspector') }
        @{ Paths = @('src/editor/editor_field.*', 'src/editor/editor_controls.*');
                                                        Tags = @('inspector', 'content', 'grid') }
        @{ Paths = @('src/editor/editor_widgets.*');    Tags = @('widget', 'chrome'); Tests = @('clock_colors') }
        @{ Paths = @('src/editor/editor_logo.*');       Tags = @('widget');    Tests = @('brand_logo_replace', 'brand_panel', 'edits_keep_window_size') }
        # Also where every side's drag is planned (Editor_Side_*).
        @{ Paths = @('src/editor/editor_structure.*');  Tags = @('structure', 'resize') }
        # Every side drag with no window (--side-drag-script).
        @{ Paths = @('src/editor/editor_side_script.*'); Tests = @('resize_every_side_nowindow') }
        @{ Paths = @('src/editor/editor_undo.*');       Tags = @('undo', 'zone', 'container', 'content') }
        @{ Paths = @('src/editor/editor_persist.*');    Tags = @('core', 'undo', 'widget', 'structure', 'move', 'inspector') }
        @{ Paths = @('src/editor/editor_left_panel.cpp'); Tags = @('structure', 'selection', 'container'); Tests = @('left_list_icons') }
        @{ Paths = @('src/editor/editor_modal.*', 'src/editor/editor_popup.*');
                                                        Tags = @('delete', 'content', 'structure', 'paste', 'picker') }
        @{ Paths = @('src/editor/editor_scrollbar.*');  Tags = @('viewport', 'inspector') }
        @{ Paths = @('src/editor/editor_overlay.*');    Tags = @('selection', 'pixels') }
        @{ Paths = @('src/editor/editor_window_chrome.*'); Tags = @('core', 'chrome', 'viewport') }
        @{ Paths = @('src/editor/editor_pill.*', 'src/editor/editor_surface.*', 'src/editor/editor_floating_panel.*');
                                                        Tags = @('chrome', 'pixels', 'inspector') }
        # The shipped layouts: the tests that copy assets.
        @{ Paths = @('assets/profiles/*');              Tags = @('move');      Tests = @('chrome_cache_pixels', 'move_every_zone_nowindow', 'resize_every_side_nowindow',
                                                                                 'capture_strip', 'capture_editor') }
        # The version and the exe's version resource.
        @{ Paths = @('src/version.h', 'src/res/*');     Tests = @('about_version') }
        @{ Paths = @('assets/values.gzl');             Tests = @('capture_strip', 'capture_editor') }
    )
}
