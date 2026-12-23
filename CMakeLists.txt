cmake_minimum_required(VERSION 3.25)
project(rayneo_spatial LANGUAGES CXX)

enable_testing()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
  add_compile_options(/W4 /permissive- /utf-8 /Zc:preprocessor)
  # RelWithDebInfo links like a debug build by default: with room for later
  # incremental links and every unused function. Same machine code without them.
  add_link_options($<$<CONFIG:RelWithDebInfo>:/INCREMENTAL:NO> $<$<CONFIG:RelWithDebInfo>:/OPT:REF>)
endif()

if(WIN32)
  add_compile_definitions(UNICODE _UNICODE)
endif()

find_package(hidapi CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_library(rayneo_layout STATIC
  src/layout/layout.cpp
  src/render/screen_geometry.cpp
)
target_include_directories(rayneo_layout PUBLIC src)
target_link_libraries(rayneo_layout PUBLIC nlohmann_json::nlohmann_json)

add_library(rayneo_vdd STATIC
  src/vdd/custom_mode.cpp
  src/vdd/display_config.cpp
  src/vdd/display_scale.cpp
  src/vdd/refresh_rate.cpp
  src/vdd/vdd_client.cpp
  src/vdd/workspace_reload.cpp
)
target_include_directories(rayneo_vdd PUBLIC src)
target_link_libraries(rayneo_vdd PUBLIC setupapi cfgmgr32 advapi32)

add_library(rayneo_capture STATIC
  src/capture/desktop_duplication.cpp
)
target_include_directories(rayneo_capture PUBLIC src)
target_link_libraries(rayneo_capture PUBLIC d3d11 dxgi)

add_library(rayneo_core STATIC
  src/imu/gt_protocol.cpp
  src/imu/raw_log.cpp
  src/imu/gt_hid.cpp
  src/imu/fusion.cpp
  src/imu/orientation_calibration.cpp
  src/imu/calibration_live.cpp
  src/imu/pose_estimator.cpp
  src/imu/pose_smoother.cpp
  src/imu/mag_heading.cpp
  src/imu/table_detector.cpp
)
target_include_directories(rayneo_core PUBLIC src)
target_link_libraries(rayneo_core PUBLIC hidapi::hidapi)

add_executable(imu_replay src/tools/imu_replay.cpp)
target_link_libraries(imu_replay PRIVATE rayneo_core)

# Cost of the IMU worker per sample against a fake hidapi defined in the
# bench itself: no device, no hidapi link. A measurement, not a test.
add_executable(imu_bench
  src/tools/imu_bench.cpp
  src/imu/imu_source.cpp
  src/imu/table_detector.cpp
  src/imu/gt_protocol.cpp
  src/imu/raw_log.cpp
  src/imu/gt_hid.cpp
  src/imu/fusion.cpp
  src/imu/pose_estimator.cpp
  src/imu/mag_heading.cpp
)
target_include_directories(imu_bench PRIVATE src $<TARGET_PROPERTY:hidapi::hidapi,INTERFACE_INCLUDE_DIRECTORIES>)

# Startup of the IMU worker against the same fake sensor.
add_executable(imu_start_selftest
  src/tools/imu_start_selftest.cpp
  src/imu/imu_source.cpp
  src/imu/table_detector.cpp
  src/imu/gt_protocol.cpp
  src/imu/raw_log.cpp
  src/imu/gt_hid.cpp
  src/imu/fusion.cpp
  src/imu/pose_estimator.cpp
  src/imu/mag_heading.cpp
)
target_include_directories(imu_start_selftest PRIVATE src $<TARGET_PROPERTY:hidapi::hidapi,INTERFACE_INCLUDE_DIRECTORIES>)
add_test(NAME imu_start_selftest COMMAND imu_start_selftest)

add_executable(gt_imu_probe src/tools/gt_imu_probe.cpp)
target_link_libraries(gt_imu_probe PRIVATE rayneo_core)

add_executable(spatial_desk
  src/app/spatial_desk.cpp
  src/app/engine_protocol.cpp
  src/app/gpu_usage.cpp
  src/app/housekeeping.cpp
  src/app/shortcut_overlay.cpp
  src/app/shortcut_panel_image.cpp
  src/app/stutter_watch.cpp
  src/app/view_comfort.cpp
  src/app_shell/ui_theme.cpp
  src/imu/imu_source.cpp
  src/render/camera.cpp
  src/render/overlay_panel.cpp
  src/render/gpu_priority.cpp
  src/render/renderer.cpp
  src/render/screen_visibility.cpp
)
target_link_libraries(spatial_desk PRIVATE rayneo_core rayneo_layout rayneo_vdd rayneo_capture d3d11 dxgi user32 gdi32
  pdh version gdiplus delayimp)
# Loaded only when frames are late (gpu_usage.cpp), and when the shortcuts panel
# is first shown (shortcut_panel_image.cpp).
target_link_options(spatial_desk PRIVATE /DELAYLOAD:pdh.dll /DELAYLOAD:version.dll /DELAYLOAD:gdiplus.dll)

# Controller application model: no windows, covered by app_selftest.
# It owns the preference file, the layout editing rules, the engine command
# contract, the telemetry tail reader and the per-session log archive.
add_library(rayneo_app_model STATIC
  src/app/engine_protocol.cpp
  src/app/view_comfort.cpp
  src/app_shell/app_config.cpp
  src/app_shell/app_layout.cpp
  src/app_shell/calibration_progress.cpp
  src/app_shell/calibration_guide.cpp
  src/app_shell/engine_commands.cpp
  src/app_shell/onboarding.cpp
  src/app_shell/recent_sessions.cpp
  src/app_shell/session_logs.cpp
  src/app_shell/smoothness_view.cpp
  src/app_shell/telemetry.cpp
  src/app_shell/ui_anim.cpp
  src/app_shell/ui_model.cpp
)
target_include_directories(rayneo_app_model PUBLIC src)
target_link_libraries(rayneo_app_model PUBLIC nlohmann_json::nlohmann_json rayneo_layout)

# Controller shell: Win32 window, tray lifecycle, engine process owner and the
# read-only health checks. Inbox Windows libraries only.
add_library(rayneo_app_ui STATIC
  src/app_shell/app_state.cpp
  src/app_shell/app_window.cpp
  src/app_shell/calibration_runner.cpp
  src/app_shell/cal_guide_window.cpp
  src/app_shell/ui_cal_guide.cpp
  src/app_shell/diagnostics.cpp
  src/app_shell/engine_client.cpp
  src/app_shell/paths.cpp
  src/app_shell/process_power.cpp
  src/app_shell/refresh_setup.cpp
  src/app_shell/tray_icon.cpp
  src/app_shell/ui_onboarding.cpp
  src/app_shell/ui_page_layout.cpp
  src/app_shell/ui_page_refresh.cpp
  src/app_shell/ui_page_smoothness.cpp
  src/app_shell/ui_pages.cpp
  src/app_shell/ui_paint.cpp
  src/app_shell/ui_retained.cpp
  src/app_shell/ui_theme.cpp
  src/app_shell/ui_widgets.cpp
)
target_include_directories(rayneo_app_ui PUBLIC src)
target_link_libraries(rayneo_app_ui PUBLIC rayneo_app_model rayneo_core rayneo_vdd user32 gdi32 shell32 gdiplus advapi32)
target_compile_definitions(rayneo_app_ui PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)

# Offscreen render of the real controller UI into PNGs (no window, no
# hardware): layout sanity checks under ctest, screenshots with --out DIR.
add_executable(ui_snapshot src/tools/ui_snapshot.cpp)
target_link_libraries(ui_snapshot PRIVATE rayneo_app_ui)
add_test(NAME ui_snapshot COMMAND ui_snapshot)

# Cost of the controller's periodic status collectors (informational).
add_executable(shell_bench src/tools/shell_bench.cpp)
target_link_libraries(shell_bench PRIVATE rayneo_app_ui)

# CPU and memory of a running controller, shown and hidden (informational).
add_executable(controller_probe src/tools/controller_probe.cpp)
target_include_directories(controller_probe PRIVATE src)
target_compile_definitions(controller_probe PRIVATE NOMINMAX)
target_link_libraries(controller_probe PRIVATE user32 shell32 psapi)

# The controller is a GUI application; spatial_desk.exe stays the renderer engine.
# The resource script is compiled only when a resource compiler is available
# (rc.exe inside the MSVC environment), so a toolchain without RC still builds.
if(WIN32)
  enable_language(RC OPTIONAL)
endif()

add_executable(rayneo_spatial_app WIN32
  src/app_shell/main.cpp
)
if(WIN32 AND CMAKE_RC_COMPILER)
  target_sources(rayneo_spatial_app PRIVATE resources/rayneo_spatial.rc)
  set_source_files_properties(resources/rayneo_spatial.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.manifest;${CMAKE_CURRENT_SOURCE_DIR}/resources/app.ico;${CMAKE_CURRENT_SOURCE_DIR}/src/app_shell/app_version.h"
  )
endif()
set_target_properties(rayneo_spatial_app PROPERTIES
  OUTPUT_NAME "RayNeo Spatial"
  WIN32_EXECUTABLE TRUE
)
# The .rc already embeds the application manifest (ID 1); suppress the
# linker's auto-generated manifest to avoid a CVT1100 duplicate resource.
target_link_options(rayneo_spatial_app PRIVATE "/MANIFEST:NO")
target_link_libraries(rayneo_spatial_app PRIVATE rayneo_app_ui)
# On the resource compiler's include path so the manifest resolves from the
# source tree rather than from the build directory.
target_include_directories(rayneo_spatial_app PRIVATE resources)

add_executable(camera_selftest
  src/tools/camera_selftest.cpp
  src/render/camera.cpp
)
target_link_libraries(camera_selftest PRIVATE rayneo_core)
add_test(NAME camera_selftest COMMAND camera_selftest)

add_executable(pose_selftest src/tools/pose_selftest.cpp)
target_link_libraries(pose_selftest PRIVATE rayneo_core)
add_test(NAME pose_selftest COMMAND pose_selftest)

add_executable(mag_heading_selftest src/tools/mag_heading_selftest.cpp)
target_link_libraries(mag_heading_selftest PRIVATE rayneo_core)
add_test(NAME mag_heading_selftest COMMAND mag_heading_selftest)

add_executable(pose_scenarios src/tools/pose_scenarios.cpp)
target_link_libraries(pose_scenarios PRIVATE rayneo_core)
add_test(NAME pose_scenarios COMMAND pose_scenarios)

add_executable(rest_selftest src/tools/rest_selftest.cpp)
target_link_libraries(rest_selftest PRIVATE rayneo_core)
add_test(NAME rest_selftest COMMAND rest_selftest)

add_executable(orientation_calibration_selftest src/tools/orientation_calibration_selftest.cpp)
target_link_libraries(orientation_calibration_selftest PRIVATE rayneo_core)
add_test(NAME orientation_calibration_selftest COMMAND orientation_calibration_selftest)

add_executable(orientation_calibrate src/tools/orientation_calibrate.cpp)
target_link_libraries(orientation_calibrate PRIVATE rayneo_core)

add_executable(protocol_selftest src/tools/protocol_selftest.cpp)
target_link_libraries(protocol_selftest PRIVATE rayneo_core)
add_test(NAME protocol_selftest COMMAND protocol_selftest)

add_executable(layout_selftest src/tools/layout_selftest.cpp)
target_link_libraries(layout_selftest PRIVATE rayneo_layout)
add_test(NAME layout_selftest COMMAND layout_selftest)

add_executable(vdd_selftest src/tools/vdd_selftest.cpp)
target_link_libraries(vdd_selftest PRIVATE rayneo_vdd)
add_test(NAME vdd_selftest COMMAND vdd_selftest)

add_executable(capture_smoketest src/tools/capture_smoketest.cpp)
target_link_libraries(capture_smoketest PRIVATE rayneo_capture dwmapi)

# Late-frame counter (with an extract of a worn session) and the choice of the
# program that kept the graphics chip busy.
add_executable(stutter_selftest
  src/tools/stutter_selftest.cpp
  src/app/engine_protocol.cpp
  src/app/gpu_usage.cpp
  src/app/stutter_watch.cpp
)
target_include_directories(stutter_selftest PRIVATE src)
target_link_libraries(stutter_selftest PRIVATE d3d11 dxgi pdh version)
add_test(NAME stutter_selftest COMMAND stutter_selftest)

# Informational timing of the engine's background jobs (no pass/fail).
add_executable(loop_bench src/tools/loop_bench.cpp src/app/housekeeping.cpp)
target_link_libraries(loop_bench PRIVATE rayneo_vdd)

add_executable(view_selftest
  src/tools/view_selftest.cpp
  src/app/housekeeping.cpp
  src/render/camera.cpp
  src/render/screen_visibility.cpp
)
target_link_libraries(view_selftest PRIVATE rayneo_core rayneo_layout)
add_test(NAME view_selftest COMMAND view_selftest "${CMAKE_SOURCE_DIR}/scratch")

add_executable(app_selftest src/tools/app_selftest.cpp)
target_link_libraries(app_selftest PRIVATE rayneo_app_model)
add_test(NAME app_selftest COMMAND app_selftest)

# The original capture and draw code, kept as the reference for pixel
# comparisons (gpu_selftest) and before/after timing (perf_bench --legacy).
add_library(rayneo_gpu_test STATIC
  src/render/camera.cpp
  src/render/overlay_panel.cpp
  src/render/gpu_priority.cpp
  src/render/renderer.cpp
  src/tools/legacy/legacy_desktop_duplication.cpp
  src/tools/legacy/legacy_renderer.cpp
)
target_link_libraries(rayneo_gpu_test PUBLIC
  rayneo_core rayneo_layout rayneo_capture d3d11 dxgi user32 gdi32)

add_executable(gpu_selftest
  src/tools/gpu_selftest.cpp
  src/app/housekeeping.cpp
  src/app/shortcut_overlay.cpp
  src/app/shortcut_panel_image.cpp
  src/app/view_comfort.cpp
  src/app_shell/ui_theme.cpp
)
target_link_libraries(gpu_selftest PRIVATE rayneo_gpu_test gdiplus)
add_test(NAME gpu_selftest COMMAND gpu_selftest)

# Another app sharing the graphics chip, for docs/performance/shared-gpu.md.
add_executable(gpu_load src/tools/gpu_load.cpp)
target_link_libraries(gpu_load PRIVATE d3d12 d3dcompiler)

# Informational before/after timing of the capture and draw path (no pass/fail).
add_executable(perf_bench src/tools/perf_bench.cpp)
target_link_libraries(perf_bench PRIVATE rayneo_gpu_test)
