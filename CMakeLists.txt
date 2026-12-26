cmake_minimum_required(VERSION 3.26)

project(betteram
    VERSION 1.0.0
    DESCRIPTION "Better Apple Music (BetterAM) - Visual, acoustic DSP, karaoke, and DJ studio for Apple Music on Windows"
    LANGUAGES CXX
)

option(BETTERAM_BUILD_TESTS "Build BetterAM unit and property test suite" ON)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

function(betteram_apply_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /utf-8)
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
endfunction()

add_library(betteram_core STATIC
    src/core/oklch.cpp
    src/core/tokens.cpp
    src/core/crypto.cpp
    src/core/compat.cpp
    src/core/state_store.cpp
    src/core/visual_host.cpp
    src/core/shader_guard.cpp
    src/core/playbar_layout.cpp
    src/core/lyrics_engine.cpp
    src/core/flagship_themes.cpp
    src/core/dsp_graph.cpp
    src/core/ui_bridge.cpp
    src/core/exchange.cpp
    src/core/command_palette.cpp
    src/core/plugin_profiler.cpp
    src/core/automix_engine.cpp
    src/core/dj_automix_dsp.cpp
    src/core/track_analyzer.cpp
    src/core/ios_automix_planner.cpp
    src/core/tap_transition_dsp.cpp
    src/core/playback_effects_dsp.cpp
    src/core/listening_stats.cpp
    src/core/custom_theme_importer.cpp
    src/core/smart_dj_planner.cpp
    src/core/i18n.cpp
    src/core/mixtape_recorder.cpp
    src/core/autoeq_importer.cpp
    src/core/neural_sing_engine.cpp
    src/core/smart_skip_store.cpp
    src/core/bookmarks_store.cpp
    src/core/extensions_engine.cpp
)
add_library(betteram::core ALIAS betteram_core)

target_include_directories(betteram_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/signalsmith-stretch
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/onnxruntime/include
)
target_link_libraries(betteram_core
    PUBLIC
        unofficial::sqlite3::sqlite3
        nlohmann_json::nlohmann_json
)
betteram_apply_warnings(betteram_core)

if(WIN32)
    add_library(betteram_win STATIC
        src/win/pe_exports.cpp
        src/win/package_attach.cpp
        src/win/presence_win32.cpp
        src/win/dcomp_surface.cpp
        src/win/audio_device_watch.cpp
        src/win/preview_lookahead.cpp
        src/win/global_hotkeys_tray.cpp
        src/win/desktop_lyrics_overlay.cpp
        src/win/karaoke_mic_studio.cpp
        src/win/sing_model_manager.cpp
        src/win/updater.cpp
    )
    target_include_directories(betteram_win PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(betteram_win PUBLIC betteram::core ole32 user32 kernel32 d3dcompiler winhttp mfplat mfreadwrite mfuuid shlwapi shell32 gdi32 gdiplus advapi32)
    betteram_apply_warnings(betteram_win)

    add_executable(betteram-host WIN32 src/host/main.cpp assets/betteram.rc)
    target_link_libraries(betteram-host PRIVATE betteram_win betteram::core)
    if(MSVC)
        target_link_options(betteram-host PRIVATE /ENTRY:mainCRTStartup)
    endif()
    betteram_apply_warnings(betteram-host)

    add_library(betteram-runtime SHARED
        src/runtime/dllmain.cpp
        src/runtime/live_xaml_engine.cpp
        src/runtime/live_exchange_ui.cpp
        src/runtime/silent_start_fix.cpp
        src/runtime/live_audio_hook.cpp
        src/runtime/avcf_overlap_hook.cpp
    )
    target_include_directories(betteram-runtime PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/build/winrt-gen
    )
    target_link_libraries(betteram-runtime PRIVATE betteram_win betteram::core windowsapp shell32)
    if(MSVC)
        target_compile_options(betteram-runtime PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /utf-8 /bigobj /await:strict)
    endif()

    add_executable(betteram src/cli/main.cpp assets/betteram.rc)
    target_link_libraries(betteram PRIVATE betteram_win betteram::core)
    betteram_apply_warnings(betteram)

    add_executable(betteram-setup WIN32 src/setup/main.cpp assets/betteram.rc)
    target_link_libraries(betteram-setup PRIVATE betteram_win betteram::core comctl32)
    if(MSVC)
        target_link_options(betteram-setup PRIVATE /ENTRY:mainCRTStartup)
    endif()
    betteram_apply_warnings(betteram-setup)
endif()

if(BETTERAM_BUILD_TESTS)
    enable_testing()

    function(betteram_add_test target_name source_file)
        add_executable(${target_name} ${source_file})
        target_link_libraries(${target_name} PRIVATE betteram::core)
        target_include_directories(${target_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        betteram_apply_warnings(${target_name})
        add_test(NAME ${target_name} COMMAND ${target_name})
    endfunction()

    betteram_add_test(betteram_test_oklch tests/test_oklch.cpp)
    betteram_add_test(betteram_test_tokens tests/test_tokens.cpp)
    betteram_add_test(betteram_test_crypto tests/test_crypto.cpp)
    betteram_add_test(betteram_test_compat tests/test_compat.cpp)
    betteram_add_test(betteram_test_state_store tests/test_state_store.cpp)
    betteram_add_test(betteram_test_visual_host tests/test_visual_host.cpp)
    betteram_add_test(betteram_test_exchange_and_ui tests/test_exchange_and_ui.cpp)
    betteram_add_test(betteram_test_ticket6_automix_and_cli tests/test_ticket6_automix_and_cli.cpp)
    betteram_add_test(betteram_test_ios_automix_planner tests/test_ios_automix_planner.cpp)
    betteram_add_test(betteram_test_tap_transition_dsp tests/test_tap_transition_dsp.cpp)
    betteram_add_test(betteram_test_playback_effects_dsp tests/test_playback_effects_dsp.cpp)
    betteram_add_test(betteram_test_listening_stats tests/test_listening_stats.cpp)
    betteram_add_test(betteram_test_sing_and_importer tests/test_sing_and_importer.cpp)
    betteram_add_test(betteram_test_dj_planner_and_i18n tests/test_dj_planner_and_i18n.cpp)
    betteram_add_test(betteram_test_mixtape_and_autoeq tests/test_mixtape_and_autoeq.cpp)
    betteram_add_test(betteram_test_neural_sing_engine tests/test_neural_sing_engine.cpp)
    betteram_add_test(betteram_test_skip_bookmarks_extensions tests/test_skip_bookmarks_extensions.cpp)

    if(WIN32)
        add_executable(betteram_test_pe_exports tests/test_pe_exports.cpp)
        target_link_libraries(betteram_test_pe_exports PRIVATE betteram_win betteram::core)
        target_include_directories(betteram_test_pe_exports PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        betteram_apply_warnings(betteram_test_pe_exports)
        add_test(NAME betteram_test_pe_exports COMMAND betteram_test_pe_exports)

        add_executable(betteram_test_ticket3_visual tests/test_ticket3_visual.cpp)
        target_link_libraries(betteram_test_ticket3_visual PRIVATE betteram_win betteram::core)
        target_include_directories(betteram_test_ticket3_visual PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        target_compile_definitions(betteram_test_ticket3_visual PRIVATE BETTERAM_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
        betteram_apply_warnings(betteram_test_ticket3_visual)
        add_test(NAME betteram_test_ticket3_visual COMMAND betteram_test_ticket3_visual)

        add_executable(betteram_test_dsp_graph tests/test_dsp_graph.cpp)
        target_link_libraries(betteram_test_dsp_graph PRIVATE betteram_win betteram::core)
        target_include_directories(betteram_test_dsp_graph PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        betteram_apply_warnings(betteram_test_dsp_graph)
        add_test(NAME betteram_test_dsp_graph COMMAND betteram_test_dsp_graph)

        add_executable(betteram_test_social_presence tests/test_social_presence.cpp)
        target_link_libraries(betteram_test_social_presence PRIVATE betteram_win betteram::core)
        target_include_directories(betteram_test_social_presence PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        betteram_apply_warnings(betteram_test_social_presence)
        add_test(NAME betteram_test_social_presence COMMAND betteram_test_social_presence)

        add_executable(betteram_test_device_profiles_and_hotkeys tests/test_device_profiles_and_hotkeys.cpp)
        target_link_libraries(betteram_test_device_profiles_and_hotkeys PRIVATE betteram_win betteram::core)
        target_include_directories(betteram_test_device_profiles_and_hotkeys PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        betteram_apply_warnings(betteram_test_device_profiles_and_hotkeys)
        add_test(NAME betteram_test_device_profiles_and_hotkeys COMMAND betteram_test_device_profiles_and_hotkeys)

        add_executable(betteram_test_desktop_lyrics tests/test_desktop_lyrics.cpp)
        target_link_libraries(betteram_test_desktop_lyrics PRIVATE betteram_win betteram::core)
        target_include_directories(betteram_test_desktop_lyrics PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        betteram_apply_warnings(betteram_test_desktop_lyrics)
        add_test(NAME betteram_test_desktop_lyrics COMMAND betteram_test_desktop_lyrics)

        add_executable(betteram_test_karaoke_mic_and_models tests/test_karaoke_mic_and_models.cpp)
        target_link_libraries(betteram_test_karaoke_mic_and_models PRIVATE betteram_win betteram::core)
        target_include_directories(betteram_test_karaoke_mic_and_models PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        betteram_apply_warnings(betteram_test_karaoke_mic_and_models)
        add_test(NAME betteram_test_karaoke_mic_and_models COMMAND betteram_test_karaoke_mic_and_models)

        add_executable(betteram_test_updater tests/test_updater.cpp)
        target_link_libraries(betteram_test_updater PRIVATE betteram_win betteram::core)
        target_include_directories(betteram_test_updater PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        betteram_apply_warnings(betteram_test_updater)
        add_test(NAME betteram_test_updater COMMAND betteram_test_updater)
    endif()
endif()
