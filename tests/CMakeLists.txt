cmake_minimum_required(VERSION 3.20)
project(SharedEngineTests LANGUAGES CXX)

enable_testing()

function(add_shared_test name)
    cmake_parse_arguments(PARSE_ARGV 1 TEST "" "" "ARGS")
    add_executable(${name} ${TEST_UNPARSED_ARGUMENTS})
    set_target_properties(${name} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_include_directories(${name} PRIVATE ../core ..)
    if(MSVC)
        target_compile_options(${name} PRIVATE /W4 /WX /utf-8)
    else()
        target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    add_test(NAME ${name} COMMAND ${name} ${TEST_ARGS})
    set_tests_properties(${name} PROPERTIES TIMEOUT 20)
endfunction()

add_shared_test(audio_policy audio_policy_tests.cpp)
add_shared_test(host_idle host_idle_tests.cpp)
add_shared_test(host_pool host_pool_tests.cpp)
add_shared_test(scene_sweep scene_sweep_tests.cpp)
add_shared_test(frame_presentation frame_presentation_tests.cpp)
add_shared_test(window_occlusion window_occlusion_tests.cpp)
add_shared_test(window_geometry window_geometry_tests.cpp)
add_shared_test(presentation_endurance presentation_endurance_tests.cpp)
set_tests_properties(presentation_endurance PROPERTIES LABELS endurance)
add_shared_test(frame_sample frame_sample_tests.cpp)
add_shared_test(performance_metrics performance_metrics_tests.cpp)
add_shared_test(presentation_extent presentation_extent_tests.cpp)
add_shared_test(view_target view_target_tests.cpp ../core/presentation/view_target.cpp)
add_shared_test(log_storage log_storage_tests.cpp)
add_shared_test(d3d12_completion d3d12_completion_tests.cpp)
add_shared_test(session_cleanup_policy session_cleanup_policy_tests.cpp)
add_shared_test(animator_pool animator_pool_tests.cpp)
add_shared_test(skin_deferral skin_deferral_tests.cpp)
add_shared_test(stall_sampler stall_sampler_tests.cpp)

find_package(Threads REQUIRED)
target_link_libraries(presentation_extent PRIVATE Threads::Threads)

if(DEFINED Python3_EXECUTABLE)
    find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
else()
    find_package(Python3 3.11 QUIET COMPONENTS Interpreter)
endif()
# Local diagnostics and their fixtures form one unit. A partial set is an error.
set(local_diagnostics OFF)
set(diagnostic_files ../scripts/retention_graph.py ../scripts/retention_report.py
                     retention_tests.py heap_report.py)
set(missing_diagnostics "")
foreach(file IN LISTS diagnostic_files)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${file}")
        set(local_diagnostics ON)
    else()
        list(APPEND missing_diagnostics "${file}")
    endif()
endforeach()
if(local_diagnostics AND missing_diagnostics)
    message(FATAL_ERROR "Diagnostics locaux incomplets — fichiers manquants : ${missing_diagnostics}")
endif()

if(Python3_Interpreter_FOUND)
    function(add_python_test name fixture)
        if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${fixture}")
            message(FATAL_ERROR "Source de test Python absente — ${fixture}")
        endif()
        add_test(NAME ${name} COMMAND "${Python3_EXECUTABLE}" -B -X utf8
            "${CMAKE_CURRENT_SOURCE_DIR}/unittest_runner.py" "${fixture}")
        set_tests_properties(${name} PROPERTIES TIMEOUT 20)
        set_property(DIRECTORY APPEND PROPERTY python_fixtures "${fixture}")
    endfunction()
    add_python_test(artifact_publish artifact_publish_tests.py)
    add_python_test(core_build_identity core_build_tests.py)
    add_python_test(dependencies dependency_tests.py)
    add_python_test(manifest_integrity manifest_tests.py)
    add_python_test(perf_summary perf_summary_tests.py)
    if(local_diagnostics)
        add_python_test(retention_report retention_tests.py)
    endif()
endif()

if(WIN32 AND MSVC)
    add_shared_test(file_check file_check_tests.cpp ../core/runtime/file_check.cpp)
    add_shared_test(native_exception native_exception_tests.cpp ../core/runtime/native_exception.cpp)
    add_shared_test(view_diagnostics view_diagnostics_tests.cpp ../core/runtime/view_diagnostics.cpp)
    target_compile_definitions(view_diagnostics PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_link_libraries(view_diagnostics PRIVATE Threads::Threads)
    add_shared_test(ui_layers ui_layers_tests.cpp ../core/sessions/ui_layers.cpp)
    add_shared_test(frame_update frame_update_tests.cpp ../core/presentation/frame_update.cpp)
    add_shared_test(frame_rate frame_rate_tests.cpp ../core/presentation/frame_rate.cpp)
    add_shared_test(canvas_layout canvas_layout_tests.cpp ../core/presentation/canvas_layout.cpp)
    add_shared_test(scene_layers scene_layers_tests.cpp ../core/world/scene_layers.cpp)
    add_shared_test(scene_visibility scene_visibility_tests.cpp ../core/world/map_frustum.cpp)
    add_shared_test(ui_contract ui_contract_tests.cpp ../core/input/device_bindings.cpp
        ../core/input/ui_event_bindings.cpp ../core/presentation/view_api.cpp)
    target_compile_definitions(ui_contract PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_include_directories(ui_contract PRIVATE ui_fixtures)
    target_compile_options(ui_contract PRIVATE "/FI${CMAKE_CURRENT_SOURCE_DIR}/ui_fixtures/ui_metadata.h")
    set_target_properties(ui_contract PROPERTIES UNITY_BUILD ON UNITY_BUILD_MODE GROUP)
    add_shared_test(text_focus text_focus_tests.cpp ../core/input/window_keyboard.cpp)
    target_link_libraries(text_focus PRIVATE user32)
    add_shared_test(pointer_queue pointer_queue_tests.cpp ../core/input/window_pointer.cpp)
    # Keep the simulated desktop local to these two fixtures. The full engine still uses Win32.
    foreach(target IN ITEMS text_focus pointer_queue)
        target_compile_options(${target} PRIVATE "/FI${CMAKE_CURRENT_SOURCE_DIR}/input_desktop.h")
    endforeach()
    target_compile_definitions(pointer_queue PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_link_libraries(pointer_queue PRIVATE user32)
    add_shared_test(render_target render_target_tests.cpp ../core/presentation/render_target.cpp
        ../core/world/camera_rendering.cpp)
    add_shared_test(view_composition view_composition_tests.cpp ../core/presentation/view_composition.cpp
        ../core/presentation/view_target.cpp ../core/presentation/render_target.cpp)
    foreach(target IN ITEMS ui_layers frame_update frame_rate canvas_layout scene_layers scene_visibility
            text_focus render_target view_composition)
        target_compile_definitions(${target} PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    endforeach()
    add_shared_test(d3d12_warp d3d12_warp_tests.cpp)
    target_link_libraries(d3d12_warp PRIVATE dxgi d3d12 Threads::Threads)
    add_shared_test(window_placement window_placement_tests.cpp)
    target_link_libraries(window_placement PRIVATE user32)
    add_shared_test(d3d11_warp d3d11_warp_tests.cpp ../core/presentation/renderers/d3d11_presenter.cpp)
    target_compile_definitions(d3d11_warp PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_link_libraries(d3d11_warp PRIVATE user32 d3d11 dxgi)
    add_shared_test(window_visibility window_visibility_tests.cpp ../core/presentation/window_visibility.cpp
        ../core/presentation/window_reveal.cpp)
    target_compile_definitions(window_visibility PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_link_libraries(window_visibility PRIVATE user32 gdi32 dwmapi)
    add_shared_test(window_lifecycle window_lifecycle_tests.cpp ../core/presentation/window_reveal.cpp
        ../core/presentation/window_visibility.cpp
        ../core/presentation/renderers/gdi_presenter.cpp)
    target_compile_definitions(window_lifecycle PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_link_libraries(window_lifecycle PRIVATE user32 gdi32)
    set_tests_properties(window_lifecycle PROPERTIES TIMEOUT 60 LABELS endurance)
    add_shared_test(log_files log_files_tests.cpp ../core/runtime/log_files.cpp
        ../standalone/diagnostics/session_header.cpp)
    target_link_libraries(log_files PRIVATE advapi32 bcrypt setupapi)
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/fixtures/shared_core_build_generated.h"
        CONTENT "namespace shared_engine { inline constexpr char CoreBuildLogLine[] = \"fixture_revision\"; }\n")
    add_shared_test(journal journal_tests.cpp ../core/runtime/journal.cpp ../core/runtime/log_files.cpp)
    target_include_directories(journal PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
    target_link_libraries(journal PRIVATE Threads::Threads)
    add_shared_test(asset_lifetime asset_lifetime_tests.cpp ../core/world/assets_purge.cpp
        ../core/world/memory_diagnostics.cpp ../core/runtime/perf_telemetry.cpp ../core/runtime/log_files.cpp)
    target_compile_definitions(asset_lifetime PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_include_directories(asset_lifetime PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
    target_link_libraries(asset_lifetime PRIVATE Threads::Threads)
    add_test(NAME perf_journal COMMAND asset_lifetime --report)
    add_test(NAME perf_disabled COMMAND asset_lifetime --disabled)
    set_tests_properties(perf_journal perf_disabled PROPERTIES TIMEOUT 20)
    add_shared_test(crash_diagnostics crash_diagnostics_tests.cpp ../core/runtime/log_files.cpp
        ../standalone/diagnostics/session_header.cpp ../standalone/diagnostics/crash_report.cpp
        ../standalone/diagnostics/log_archive.cpp ../standalone/diagnostics/session_diagnostics.cpp)
    target_link_libraries(crash_diagnostics PRIVATE advapi32 bcrypt setupapi cabinet dbghelp)
    add_shared_test(sentry_guard sentry_guard_tests.cpp ../standalone/diagnostics/sentry_guard.cpp)
    add_shared_test(log_archive log_archive_tests.cpp ../core/runtime/log_files.cpp
        ../standalone/diagnostics/log_archive.cpp)
    target_link_libraries(log_archive PRIVATE cabinet Threads::Threads)
    add_shared_test(gdi_allocation gdi_allocation_tests.cpp ../core/presentation/renderers/gdi_presenter.cpp)
    target_compile_definitions(gdi_allocation PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_link_libraries(gdi_allocation PRIVATE gdi32 user32)
    set_tests_properties(log_archive journal gdi_allocation asset_lifetime PROPERTIES LABELS endurance)
    add_shared_test(gdi_paint gdi_paint_tests.cpp ../core/presentation/renderers/gdi_presenter.cpp)
    target_compile_definitions(gdi_paint PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_link_libraries(gdi_paint PRIVATE gdi32 user32)
    add_shared_test(gdi_multiview gdi_multiview_tests.cpp ../core/presentation/renderers/gdi_presenter.cpp)
    target_compile_definitions(gdi_multiview PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_link_libraries(gdi_multiview PRIVATE gdi32 user32)
    add_shared_test(audio_integration audio_integration_tests.cpp ../core/audio/audio_fmod.cpp
        ../core/audio/audio_playback.cpp)
    target_compile_definitions(audio_integration PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    add_shared_test(audio_playback audio_playback_tests.cpp ../core/audio/audio_playback.cpp)
    target_compile_definitions(audio_playback PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)

    set(domain_headers audio/audio_bindings audio/audio_playback engine_types input/input_state presentation/renderers/gdi_presenter
        presentation/renderers/d3d11_presenter presentation/renderers/d3d12_presenter presentation/renderers/d3d12_completion
        presentation/renderers/d3d12_diagnostics presentation/window_placement
        presentation/view_api presentation/view_state presentation/frame_rate_policy
        presentation/window_reveal presentation/window_occlusion presentation/window_visibility
        presentation/renderers/dib_buffers
        runtime/file_check runtime/journal runtime/runtime_state runtime/native_exception session_abi windows_api
        sessions/layer_state sessions/options_state sessions/session_cleanup_policy sessions/session_state sessions/ui_state sessions/view_bindings
        presentation/render_target presentation/view_composition presentation/view_target world/map_state world/world_state
        world/scene_layers world/skin_deferral world/urp_camera_fields)
    set(header_probes)
    foreach(header IN LISTS domain_headers)
        set(probe "${CMAKE_CURRENT_BINARY_DIR}/header-probes/${header}_probe.cpp")
        file(GENERATE OUTPUT "${probe}" CONTENT "#include \"${header}.h\"\n")
        list(APPEND header_probes "${probe}")
    endforeach()
    add_library(domain_header_contracts OBJECT ${header_probes}
        ../standalone/host/standalone_host.cpp
        ../core/world/entity_population.cpp
        ../core/world/world_entities.cpp
        ../core/sessions/session_options.cpp ../core/sessions/session_view_callbacks.cpp
        ../core/presentation/win32_view.cpp ../core/presentation/view_api.cpp
        ../core/presentation/renderers/d3d11_presenter.cpp
        ../core/presentation/renderers/d3d12_presenter.cpp
        ../core/input/ui_event_bindings.cpp
        ../core/input/input_devices.cpp ../core/sessions/session_network.cpp
        ../core/world/animator_pool.cpp ../core/world/skin_deferral.cpp)
    target_compile_features(domain_header_contracts PRIVATE cxx_std_17)
    target_compile_options(domain_header_contracts PRIVATE /W4 /WX /utf-8)
    target_compile_definitions(domain_header_contracts PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
    target_include_directories(domain_header_contracts PRIVATE ../core .. "${CMAKE_CURRENT_BINARY_DIR}/fixtures")

    set(SHARED_ENGINE_SYMBOLS_DIR "" CACHE PATH "Directory containing the validation build's client_symbols_generated.h")
    if(SHARED_ENGINE_SYMBOLS_DIR)
        if(NOT EXISTS "${SHARED_ENGINE_SYMBOLS_DIR}/client_symbols_generated.h")
            message(FATAL_ERROR "Catalogue de symboles généré absent de ${SHARED_ENGINE_SYMBOLS_DIR}")
        endif()
        target_include_directories(domain_header_contracts BEFORE PRIVATE "${SHARED_ENGINE_SYMBOLS_DIR}")
        target_sources(domain_header_contracts PRIVATE
            ../core/dispatch.cpp ../core/input/device_bindings.cpp
            ../core/runtime/core_il2cpp.cpp ../core/runtime/presentation_bindings.cpp
            ../core/sessions/session_context.cpp ../core/sessions/static_isolation.cpp
            ../core/sessions/ui_bootstrap.cpp)
    endif()

    if(SHARED_ENGINE_SYMBOLS_DIR AND Python3_Interpreter_FOUND)
        execute_process(COMMAND "${Python3_EXECUTABLE}" -B -X utf8 -c
            "from core_build import CORE_SOURCES; print(';'.join(p.as_posix() for p in CORE_SOURCES))"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../scripts"
            OUTPUT_VARIABLE core_sources OUTPUT_STRIP_TRAILING_WHITESPACE ENCODING UTF-8 COMMAND_ERROR_IS_FATAL ANY)
        add_shared_test(view_lifetime view_lifetime_tests.cpp offline_host.cpp ${core_sources} ARGS publication)
        # Both users of the inline placement helpers must see the same Win32 declarations.
        set_property(SOURCE ../core/presentation/win32_view.cpp ../core/presentation/window_reveal.cpp
            ../core/input/window_pointer.cpp ../core/input/input_devices.cpp APPEND PROPERTY COMPILE_OPTIONS
            "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,view_lifetime>:/FI${CMAKE_CURRENT_SOURCE_DIR}/display_fixture.h>")
        # Compile private helpers and their cases in the same translation unit without exporting test hooks.
        set_target_properties(view_lifetime PROPERTIES UNITY_BUILD ON UNITY_BUILD_MODE GROUP)
        target_sources(view_lifetime PRIVATE frame_delivery_cases.cpp isolation_cases.cpp sprite_cache_cases.cpp heap_cases.cpp
            metadata_cases.cpp queue_cases.cpp presenter_cases.cpp warp_frame_cases.cpp release_cases.cpp skin_cases.cpp
            fighter_reset_cases.cpp detached_ui_cases.cpp)
        set_source_files_properties(../core/input/ui_event_bindings.cpp ../core/presentation/view_api.cpp
            metadata_cases.cpp PROPERTIES UNITY_GROUP metadata)
        set_source_files_properties(../core/world/animator_pool.cpp queue_cases.cpp PROPERTIES UNITY_GROUP animator)
        set_source_files_properties(../core/world/skin_deferral.cpp skin_cases.cpp PROPERTIES UNITY_GROUP skin)
        set_source_files_properties(../core/sessions/session_network.cpp release_cases.cpp PROPERTIES UNITY_GROUP release)
        set_source_files_properties(../core/presentation/renderers/d3d12_presenter.cpp
            presenter_cases.cpp warp_frame_cases.cpp PROPERTIES UNITY_GROUP presenter)
        foreach(scenario IN ITEMS focus cleanup options map ownership camera shaders input pointer dispatch runtime
                                  creation delivery resize events displays dpi resize_burst viewport collections factories eviction sprites
                                  metadata animator worker release presenter warp warp_resize skin fighter_reset detached_ui)
            add_test(NAME view_${scenario} COMMAND view_lifetime ${scenario})
            set_tests_properties(view_${scenario} PROPERTIES TIMEOUT 20)
        endforeach()
        target_compile_definitions(view_lifetime PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
        target_include_directories(view_lifetime PRIVATE "${SHARED_ENGINE_SYMBOLS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
        target_link_libraries(view_lifetime PRIVATE user32 gdi32 dxgi d3d12)
        if(local_diagnostics)
            add_test(NAME heap_report COMMAND "${Python3_EXECUTABLE}" -B -X utf8
                "${CMAKE_CURRENT_SOURCE_DIR}/heap_report.py" "$<TARGET_FILE:view_lifetime>")
            set_tests_properties(heap_report PROPERTIES TIMEOUT 20)
        endif()
    endif()

    set(SHARED_ENGINE_TEST_DLL "" CACHE FILEPATH "Standalone DLL produced by the build being validated")
    set(SHARED_ENGINE_REFERENCE_DLL "" CACHE FILEPATH "Second standalone DLL for byte comparison")
    if(SHARED_ENGINE_REFERENCE_DLL AND NOT SHARED_ENGINE_TEST_DLL)
        message(FATAL_ERROR "La vérification de reproductibilité exige les deux DLL.")
    endif()
    if(SHARED_ENGINE_TEST_DLL)
        if(NOT EXISTS "${SHARED_ENGINE_TEST_DLL}" OR IS_DIRECTORY "${SHARED_ENGINE_TEST_DLL}")
            message(FATAL_ERROR "DLL de validation introuvable. Compiler le standalone avant le test de bout en bout.")
        endif()
        add_shared_test(standalone_e2e standalone_e2e_tests.cpp
            ../standalone/loading/startup_loading.cpp ../standalone/host/background_surface.cpp
            ../core/presentation/window_reveal.cpp ../core/presentation/renderers/gdi_presenter.cpp
            ARGS "${SHARED_ENGINE_TEST_DLL}")
        target_compile_definitions(standalone_e2e PRIVATE DOFUS_SHARED_ENGINE UNICODE _UNICODE)
        target_link_libraries(standalone_e2e PRIVATE advapi32 gdi32 ole32 user32)
        set_tests_properties(standalone_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 40 LABELS e2e)
        if(Python3_Interpreter_FOUND)
            # Identical binaries can both be stale. Check the source revision before loading the DLL.
            add_test(NAME standalone_core_identity
                COMMAND "${Python3_EXECUTABLE}" -B -X utf8 "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/core_build.py"
                        "${SHARED_ENGINE_TEST_DLL}")
            set_tests_properties(standalone_core_identity PROPERTIES
                FIXTURES_SETUP current_package TIMEOUT 20 LABELS e2e)
            set_tests_properties(standalone_e2e PROPERTIES FIXTURES_REQUIRED current_package)
        endif()
        if(SHARED_ENGINE_REFERENCE_DLL)
            if(NOT EXISTS "${SHARED_ENGINE_REFERENCE_DLL}" OR IS_DIRECTORY "${SHARED_ENGINE_REFERENCE_DLL}")
                message(FATAL_ERROR "DLL de référence introuvable.")
            endif()
            file(REAL_PATH "${SHARED_ENGINE_TEST_DLL}" tested_file)
            file(REAL_PATH "${SHARED_ENGINE_REFERENCE_DLL}" reference_file)
            string(TOLOWER "${tested_file}" tested_file)
            string(TOLOWER "${reference_file}" reference_file)
            if(tested_file STREQUAL reference_file)
                message(FATAL_ERROR "La comparaison exige deux fichiers distincts.")
            endif()
            add_test(NAME standalone_reproducibility
                COMMAND "${CMAKE_COMMAND}" -E compare_files "${SHARED_ENGINE_TEST_DLL}" "${SHARED_ENGINE_REFERENCE_DLL}")
            set_tests_properties(standalone_reproducibility PROPERTIES LABELS e2e)
        endif()
    endif()
endif()

include(test_scope.cmake)
