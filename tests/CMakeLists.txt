cmake_minimum_required(VERSION 3.28)
project(DWOriginsVRStereoTests LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The stereo test requires x64 Windows MSVC and D3D12 WARP.")
endif()

find_path(OPENXR_INCLUDE_DIR openxr/openxr.h REQUIRED)
option(DWORIGINSVR_TEST_HUD_PIXELS "Read back WARP HUD and depth output pixels" ON)

set(DWVR_XR_SESSION_SOURCES
    xr_mock_runtime.cpp
    ../src/xr_session.cpp
    ../src/xr_session_swapchains.cpp
    ../src/xr_session_transfer.cpp
    ../src/xr_blit.cpp
    ../src/xr_curved_hud.cpp
    ../src/xr_curved_hud_math.cpp
    ../src/xr_depth_blit.cpp
)

set(DWVR_STEREO_MATH_SOURCES
    ../src/katana_stereo_camera.cpp
    ../src/katana_stereo_sky_math.cpp
    ../src/katana_stereo_ui_math.cpp
)

function(dwvr_configure_test target)
    set_property(TARGET ${target} PROPERTY CXX_SCAN_FOR_MODULES OFF)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
    target_include_directories(${target} PRIVATE ../src "${OPENXR_INCLUDE_DIR}")
endfunction()

add_executable(xr_stereo_pair_test
    xr_stereo_pair_test.cpp
    ${DWVR_XR_SESSION_SOURCES}
)
dwvr_configure_test(xr_stereo_pair_test)
target_compile_definitions(xr_stereo_pair_test PRIVATE DWORIGINSVR_XR_SESSION_TEST_ONLY)
target_link_libraries(xr_stereo_pair_test PRIVATE d3d12 d3dcompiler dxgi)

add_executable(xr_curved_hud_test
    xr_curved_hud_test.cpp
    ${DWVR_XR_SESSION_SOURCES}
)
dwvr_configure_test(xr_curved_hud_test)
target_compile_definitions(xr_curved_hud_test PRIVATE DWORIGINSVR_XR_SESSION_TEST_ONLY)
if(NOT DWORIGINSVR_TEST_HUD_PIXELS)
    target_compile_definitions(xr_stereo_pair_test PRIVATE DWORIGINSVR_SKIP_HUD_PIXELS)
    target_compile_definitions(xr_curved_hud_test PRIVATE DWORIGINSVR_SKIP_HUD_PIXELS)
endif()
target_link_libraries(xr_curved_hud_test PRIVATE d3d12 d3dcompiler dxgi)

add_executable(katana_dlss_stereo_test
    katana_dlss_stereo_test.cpp
)
dwvr_configure_test(katana_dlss_stereo_test)

add_executable(katana_stereo_optics_test
    katana_stereo_optics_test.cpp
    ${DWVR_STEREO_MATH_SOURCES}
    ../src/xr_blit.cpp
    ../src/xr_depth_blit.cpp
)
dwvr_configure_test(katana_stereo_optics_test)
target_link_libraries(katana_stereo_optics_test PRIVATE d3d12 d3dcompiler)

add_executable(katana_stereo_hud_test
    katana_stereo_hud_test.cpp
    ${DWVR_STEREO_MATH_SOURCES}
    ../src/xr_blit.cpp
    ../src/xr_curved_hud.cpp
    ../src/xr_curved_hud_math.cpp
)
dwvr_configure_test(katana_stereo_hud_test)
target_link_libraries(katana_stereo_hud_test PRIVATE d3d12 d3dcompiler)

add_executable(katana_stereo_overhead_test
    katana_stereo_overhead_test.cpp
    ${DWVR_STEREO_MATH_SOURCES}
)
dwvr_configure_test(katana_stereo_overhead_test)

add_executable(katana_stereo_runtime_test
    katana_stereo_runtime_test.cpp
    ../src/katana_menu_state.cpp
    ${DWVR_STEREO_MATH_SOURCES}
    ../src/xr_blit.cpp
    ../src/xr_curved_hud.cpp
    ../src/xr_curved_hud_math.cpp
)
dwvr_configure_test(katana_stereo_runtime_test)
target_link_libraries(katana_stereo_runtime_test PRIVATE d3d12 d3dcompiler)

add_executable(vr_launch_mode_test
    vr_launch_mode_test.cpp
    ../src/vr_launch_mode.cpp
)
dwvr_configure_test(vr_launch_mode_test)
target_compile_definitions(vr_launch_mode_test PRIVATE DWORIGINSVR_LAUNCH_MODE_PURE_ONLY)

add_executable(katana_eye_adaptation_parity_test
    katana_eye_adaptation_parity_test.cpp
)
dwvr_configure_test(katana_eye_adaptation_parity_test)

add_executable(katana_asymmetric_probe_test
    katana_asymmetric_probe_test.cpp
    ${DWVR_STEREO_MATH_SOURCES}
    ../src/xr_blit.cpp
)
dwvr_configure_test(katana_asymmetric_probe_test)
target_link_libraries(katana_asymmetric_probe_test PRIVATE d3d12 d3dcompiler)

enable_testing()
foreach(test_suite
    xr_stereo_pair
    xr_curved_hud
    katana_dlss_stereo
    katana_stereo_optics
    katana_stereo_hud
    katana_stereo_overhead
    katana_stereo_runtime
    vr_launch_mode
    katana_eye_adaptation_parity
    katana_asymmetric_probe
)
    add_test(NAME ${test_suite} COMMAND ${test_suite}_test)
    set_tests_properties(${test_suite} PROPERTIES TIMEOUT 30)
endforeach()
