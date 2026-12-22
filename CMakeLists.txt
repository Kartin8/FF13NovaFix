cmake_minimum_required(VERSION 3.21)
project(NovaFix VERSION 1.0.2 LANGUAGES C CXX RC)


if(NOT WIN32)
    message(FATAL_ERROR "NovaFix must be built for a Windows target")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "NovaFix must be built for x86")
endif()
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
elseif(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "Supported compilers are MSVC and LLVM-MinGW Clang")
endif()

add_subdirectory(third_party/minhook EXCLUDE_FROM_ALL)

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(src/version.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/version.h" @ONLY)
configure_file(src/novafix.rc.in "${CMAKE_CURRENT_BINARY_DIR}/generated/novafix.rc" @ONLY)
set(EXPORT_SYMBOL_PREFIX "")
if(MSVC)
    set(EXPORT_SYMBOL_PREFIX "_")
endif()
configure_file(src/proxy_exports.def.in
               "${CMAKE_CURRENT_BINARY_DIR}/generated/proxy_exports.def" @ONLY)

set(NOVAFIX_SOURCES
    src/d3d9/shaders/alpha_shadow_variants.cpp
    src/diagnostics/hook_profiler.cpp
    src/diagnostics/log.cpp
    src/common/module_path.cpp
    src/compat/addons/addon_loader.cpp
    src/compat/addons/addon_storage.cpp
    src/compat/addons/native_notifications.cpp
    src/compat/addons/native_notification_text.cpp
    src/compat/addons/plugin_controls.cpp
    src/compat/addons/plugin_descriptor.cpp
    src/compat/addons/plugin_descriptor_controls.cpp
    src/compat/compatibility.cpp
    src/compat/modules/loaded_modules.cpp
    src/compat/platform.cpp
    src/d3d9/backend.cpp
    src/d3d9/reshade_chain.cpp
    src/d3d9/device/device_hooks.cpp
    src/d3d9/device/device_registry.cpp
    src/d3d9/device/device_shader_hooks.cpp
    src/d3d9/device/device_state_hooks.cpp
    src/d3d9/device/factory_hooks.cpp
    src/d3d9/device/mip_lod_bias_controller.cpp
    src/d3d9/shaders/minimap_shader_variant.cpp
    src/d3d9/presentation/presentation_setup.cpp
    src/d3d9/device/redundant_state_filter.cpp
    src/d3d9/shaders/shader_bytecode_identity.cpp
    src/d3d9/shaders/shader_corrections.cpp
    src/d3d9/presentation/presentation_router.cpp
    src/d3d9/presentation/swap_chain_proxy.cpp
    src/diagnostics/crash_dumps.cpp
    src/display/display_profile.cpp
    src/display/aspect_ratio.cpp
    src/display/dpi_awareness.cpp
    src/display/monitor_layout.cpp
    src/display/scissor_transform.cpp
    src/game/core/features.cpp
    src/game/core/game_profile.cpp
    src/game/core/image_view.cpp
    src/game/shared/controllers/controller_hotplug.cpp
    src/game/shared/controllers/controller_hotplug_backend.cpp
    src/game/shared/controllers/controller_vibration.cpp
    src/game/shared/timing/cutscene_terminal_frame_runtime.cpp
    src/game/shared/graceful_shutdown.cpp
    src/game/shared/language_override.cpp
    src/game/shared/timing/facial_animation_timing.cpp
    src/game/shared/timing/map_navigation_timing.cpp
    src/game/shared/ui/startup_module_notification.cpp
    src/game/steam/steam_achievement_queue.cpp
    src/game/steam/steam_keyboard.cpp
    src/game/steam/steam_cloud_safety.cpp
    src/game/steam/steam_remote_storage_proxy.cpp
    src/game/steam/steam_save_files.cpp
    src/game/titles/ff13/title_adapter.cpp
    src/game/titles/ff13/camera/aspect_ratio.cpp
    src/game/titles/ff13/rendering/composition_aspect.cpp
    src/game/titles/ff13/rendering/movie_aspect.cpp
    src/game/titles/ff13/ui/backdrop/backdrop_capture.cpp
    src/game/titles/ff13/ui/battle_hud_layout.cpp
    src/game/titles/ff13/ui/gui_aspect.cpp
    src/game/titles/ff13/ui/map_alert_vfx.cpp
    src/game/titles/ff13/ui/menu/menu_aspect.cpp
    src/game/titles/ff13/ui/menu/menu_chrome.cpp
    src/game/titles/ff13/ui/menu/menu_layout.cpp
    src/game/titles/ff13/ui/menu/menu_list_clip.cpp
    src/game/titles/ff13/animation/motion_blend_correction.cpp
    src/game/titles/ff13/audio/filter_hang_fix.cpp
    src/game/titles/ff13/timing/cutscene_terminal_frame.cpp
    src/game/titles/ff13/timing/fast_mutex.cpp
    src/game/titles/ff13/timing/frame_pacing_runtime.cpp
    src/game/titles/ff13/timing/step_counter_correction.cpp
    src/game/titles/ff13/rendering/gpu_sync_opt.cpp
    src/game/titles/ff13/rendering/nautilus_crash_fix.cpp
    src/game/titles/ff13/rendering/shadows/hw_pcf.cpp
    src/game/titles/ff13/rendering/shadows/hw_pcf_kernel.cpp
    src/game/titles/ff13/rendering/shadows/hw_pcf_shader.cpp
    src/game/titles/ff13/rendering/simd_math_opt.cpp
    src/game/titles/ff13/ui/prompts/prompt_layout_registry.cpp
    src/game/titles/ff13/ui/prompts/prompt_mode_manager.cpp
    src/game/titles/ff13/ui/scissor_fix.cpp
    src/game/titles/ff13/titan_route_correction.cpp
    src/game/titles/ff13/ui/addon_notification.cpp
    src/game/titles/ff13_2/title_adapter.cpp
    src/game/titles/ff13_2/animation/chain_timing.cpp
    src/game/titles/ff13_2/animation/root_motion.cpp
    src/game/titles/ff13_2/camera/chocobo_race.cpp
    src/game/titles/ff13_2/camera/aspect_ratio.cpp
    src/game/titles/ff13_2/ui/gui_aspect.cpp
    src/game/titles/ff13_2/ui/battle_hud_layout.cpp
    src/game/titles/ff13_2/ui/title_vfx_aspect.cpp
    src/game/titles/ff13_2/rendering/movie_aspect.cpp
    src/game/titles/ff13_2/ui/map_alert_vfx.cpp
    src/game/titles/ff13_2/camera/scene_a_bahamut.cpp
    src/game/titles/ff13_2/rendering/gpu_sync_opt.cpp
    src/game/titles/ff13_2/rendering/hud_sampling.cpp
    src/game/titles/ff13_2/rendering/simd_math_opt.cpp
    src/game/titles/ff13_2/rendering/stream_binding_opt.cpp
    src/game/titles/ff13_2/rendering/shadows/direct_atlas.cpp
    src/game/titles/ff13_2/rendering/shadows/fixed_depth.cpp
    src/game/titles/ff13_2/rendering/shadows/optimization.cpp
    src/game/titles/ff13_2/resources/budget.cpp
    src/game/titles/ff13_2/resources/loader_opt.cpp
    src/game/titles/ff13_2/resources/unwrap.cpp
    src/game/titles/ff13_2/timing/frame_pacing_runtime.cpp
    src/game/titles/ff13_2/timing/cutscene_terminal_frame.cpp
    src/game/titles/ff13_2/timing/fast_mutex.cpp
    src/game/titles/ff13_2/ui/prompt_layout_registry.cpp
    src/game/titles/ff13_2/ui/prompt_mode_manager.cpp
    src/game/titles/ff13_2/ui/qte/qte_prompt_lifecycle.cpp
    src/game/titles/ff13_2/ui/qte/qte_visual_bundles.cpp
    src/game/titles/ff13_2/ui/addon_notification.cpp
    src/game/titles/ff13_2/ui/main_menu_frame.cpp
    src/game/titles/ff13_2/ui/crystarium_list.cpp
    src/game/titles/ff13_2/ui/menu_chrome.cpp
    src/game/titles/lightning_returns/title_adapter.cpp
    src/game/titles/lightning_returns/camera/fov.cpp
    src/game/titles/lightning_returns/rendering/render_opt.cpp
    src/game/titles/lightning_returns/rendering/simd_math_opt.cpp
    src/game/titles/lightning_returns/resources/loader_opt.cpp
    src/game/titles/lightning_returns/timing/fast_mutex.cpp
    src/game/titles/lightning_returns/timing/frame_pacing_runtime.cpp
    src/game/titles/lightning_returns/naming/chocobo_name.cpp
    src/game/titles/lightning_returns/naming/map_marker_name.cpp
    src/game/titles/lightning_returns/naming/schemata_name.cpp
    src/game/titles/lightning_returns/snapshot/capture_pipeline.cpp
    src/game/titles/lightning_returns/snapshot/image_capture.cpp
    src/game/titles/lightning_returns/snapshot/message_editor_redirect.cpp
    src/game/titles/lightning_returns/snapshot/mode_controller.cpp
    src/game/titles/lightning_returns/snapshot/outerworld_menu.cpp
    src/game/titles/lightning_returns/ui/native_menu_bridge.cpp
    src/game/titles/lightning_returns/ui/window_menu_win32.cpp
    src/game/titles/lightning_returns/ui/button_guides/registry.cpp
    src/game/titles/lightning_returns/ui/button_guides/snapshot_hud_guide.cpp
    src/game/titles/lightning_returns/ui/prompt_mode_manager.cpp
    src/game/titles/lightning_returns/ui/message_window.cpp
    src/game/titles/lightning_returns/ui/addon_notification.cpp
    src/game/titles/lightning_returns/ui/text_editor/editor.cpp
    src/game/titles/lightning_returns/ui/text_editor/game_text_converter.cpp
    src/game/titles/lightning_returns/ui/text_editor/input_handler.cpp
    src/game/titles/lightning_returns/ui/text_editor/message_window_adapter.cpp
    src/settings/graphics_settings.cpp
    src/settings/game_settings.cpp
    src/settings/default_config.cpp
    src/settings/input_settings.cpp
    src/settings/ini_value.cpp
    src/settings/performance_settings.cpp
    src/input/activity.cpp
    src/input/axis_activity.cpp
    src/input/direct_input/direct_input.cpp
    src/input/direct_input/direct_input_diagnostics.cpp
    src/input/direct_input/direct_input_state.cpp
    src/overlay/input/overlay_hotkey.cpp
    src/overlay/msdf_dx9_shader.cpp
    src/overlay/msdf_font_loader.cpp
    src/overlay/input/overlay_gamepad.cpp
    src/input/xinput_backend.cpp
    src/input/win32_input.cpp
    src/launcher/command_line.cpp
    src/notifications/sounds.cpp
    src/overlay/overlay.cpp
    src/overlay/overlay_style.cpp
    src/overlay/settings_window.cpp
    src/overlay/ui_state.cpp
    src/patch/detour32.cpp
    src/patch/iat_hook.cpp
    src/patch/memory_access.cpp
    src/patch/pointer_hook.cpp
    src/patch/relative_branch.cpp
    src/patch/registry.cpp
    src/patch/signature.cpp
    src/patch/transaction.cpp
    src/performance/frame_limiter.cpp
    src/performance/frame_metrics.cpp
    src/performance/scheduling_stability.cpp
    src/runtime/restart.cpp
    src/runtime/early_d3d_dispatch.cpp
    src/runtime/bootstrap.cpp
    src/overlay/panels/graphics_panel.cpp
    src/overlay/panels/diagnostics_panel.cpp
    src/overlay/panels/input_panel.cpp
    src/overlay/panels/other_panel.cpp
    src/overlay/panels/performance_panel.cpp
    src/overlay/panels/plugin_panel.cpp
    src/overlay/panels/settings_widgets.cpp
    src/dllmain.cpp
    src/proxy_exports.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/generated/novafix.rc")

if(MSVC)
    list(APPEND NOVAFIX_SOURCES src/common/guarded_call.cpp)
else()
    # Keep x86 SEH in one MSVC-ABI object; the rest remains GNU ABI.
    get_filename_component(LLVM_MINGW_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_program(LLVM_MINGW_HOST_CLANGXX
        NAMES clang++ clang++.exe
        HINTS "${LLVM_MINGW_BIN_DIR}"
        NO_DEFAULT_PATH
        REQUIRED)
    set(GUARDED_CALL_OBJECT "${CMAKE_CURRENT_BINARY_DIR}/guarded_call.obj")
    add_custom_command(
        OUTPUT "${GUARDED_CALL_OBJECT}"
        COMMAND "${LLVM_MINGW_HOST_CLANGXX}"
                --target=i686-pc-windows-msvc
                -O2 -fno-exceptions -fno-rtti
                -c "${CMAKE_CURRENT_SOURCE_DIR}/src/common/guarded_call.cpp"
                -o "${GUARDED_CALL_OBJECT}"
        DEPENDS src/common/guarded_call.cpp
        VERBATIM)
    set_source_files_properties("${GUARDED_CALL_OBJECT}"
        PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
    list(APPEND NOVAFIX_SOURCES "${GUARDED_CALL_OBJECT}")
endif()

set(MSDFGEN_SOURCES
    third_party/msdfgen/core/Contour.cpp
    third_party/msdfgen/core/DistanceMapping.cpp
    third_party/msdfgen/core/EdgeHolder.cpp
    third_party/msdfgen/core/MSDFErrorCorrection.cpp
    third_party/msdfgen/core/Projection.cpp
    third_party/msdfgen/core/Scanline.cpp
    third_party/msdfgen/core/Shape.cpp
    third_party/msdfgen/core/contour-combiners.cpp
    third_party/msdfgen/core/edge-coloring.cpp
    third_party/msdfgen/core/edge-segments.cpp
    third_party/msdfgen/core/edge-selectors.cpp
    third_party/msdfgen/core/equation-solver.cpp
    third_party/msdfgen/core/msdf-error-correction.cpp
    third_party/msdfgen/core/msdfgen.cpp
    third_party/msdfgen/core/rasterization.cpp
    third_party/msdfgen/core/sdf-error-estimation.cpp)

add_library(msdfgen_core STATIC ${MSDFGEN_SOURCES})
target_include_directories(msdfgen_core SYSTEM PUBLIC third_party/msdfgen)
target_compile_features(msdfgen_core PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(msdfgen_core PRIVATE /W0 /EHsc)
else()
    target_compile_options(msdfgen_core PRIVATE -w)
endif()

set(IMGUI_SOURCES
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_win32.cpp
    third_party/imgui/backends/imgui_impl_dx9.cpp)

add_library(d3d9 SHARED ${NOVAFIX_SOURCES} ${IMGUI_SOURCES})
target_sources(d3d9 PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated/proxy_exports.def")
target_include_directories(d3d9 PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    include
    src
    third_party/imgui
    third_party/imgui/backends)
target_link_libraries(d3d9 PRIVATE msdfgen_core)
target_compile_features(d3d9 PRIVATE cxx_std_20)
target_compile_definitions(d3d9 PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    WINVER=0x0602
    _WIN32_WINNT=0x0602
    UNICODE
    _UNICODE
    IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)
if(MSVC)
    target_compile_options(d3d9 PRIVATE
        /W4 /WX /EHsc /permissive-
        $<$<CONFIG:Release>:/Gw>
        $<$<CONFIG:Release>:/Gy>
        $<$<CONFIG:Release>:/GL>)
else()
    target_compile_options(d3d9 PRIVATE
        -Wall -Wextra -Werror
        -Wno-unknown-pragmas
        -fms-extensions)
endif()

target_link_libraries(d3d9 PRIVATE
    comctl32 dwmapi dxguid ole32 shell32 user32 version windowscodecs winmm minhook)
if(MSVC)
    target_link_options(d3d9 PRIVATE
        $<$<CONFIG:Release>:/OPT:REF>
        $<$<CONFIG:Release>:/OPT:ICF>
        $<$<CONFIG:Release>:/MAP>
        $<$<CONFIG:Release>:/LTCG>)
else()
    target_link_options(d3d9 PRIVATE -static -Wl,--strip-all)
endif()
set_target_properties(d3d9 PROPERTIES OUTPUT_NAME d3d9 PREFIX "")
