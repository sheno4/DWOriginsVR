cmake_minimum_required(VERSION 3.28)
project(DWOriginsVRStereoTests LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The stereo test requires x64 Windows MSVC and D3D12 WARP.")
endif()

find_path(OPENXR_INCLUDE_DIR openxr/openxr.h REQUIRED)

add_executable(xr_stereo_pair_test
    xr_stereo_pair_test.cpp
    ../src/xr_session.cpp
    ../src/xr_session_transfer.cpp
    ../src/xr_blit.cpp
    ../src/xr_curved_hud.cpp
)
set_property(TARGET xr_stereo_pair_test PROPERTY CXX_SCAN_FOR_MODULES OFF)
target_compile_features(xr_stereo_pair_test PRIVATE cxx_std_20)
target_compile_definitions(xr_stereo_pair_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(xr_stereo_pair_test PRIVATE /W4 /permissive- /utf-8)
target_include_directories(xr_stereo_pair_test PRIVATE ../src "${OPENXR_INCLUDE_DIR}")
target_link_libraries(xr_stereo_pair_test PRIVATE d3d12 d3dcompiler dxgi)

add_executable(katana_dlss_stereo_test
    katana_dlss_stereo_test.cpp
)
set_property(TARGET katana_dlss_stereo_test PROPERTY CXX_SCAN_FOR_MODULES OFF)
target_compile_features(katana_dlss_stereo_test PRIVATE cxx_std_20)
target_compile_definitions(katana_dlss_stereo_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(katana_dlss_stereo_test PRIVATE /W4 /permissive- /utf-8)
target_include_directories(katana_dlss_stereo_test PRIVATE ../src)

add_executable(katana_stereo_optics_test
    katana_stereo_optics_test.cpp
    ../src/katana_stereo.cpp
    ../src/xr_blit.cpp
    ../src/xr_curved_hud.cpp
)
set_property(TARGET katana_stereo_optics_test PROPERTY CXX_SCAN_FOR_MODULES OFF)
target_compile_features(katana_stereo_optics_test PRIVATE cxx_std_20)
target_compile_definitions(katana_stereo_optics_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(katana_stereo_optics_test PRIVATE /W4 /permissive- /utf-8)
target_include_directories(katana_stereo_optics_test PRIVATE ../src "${OPENXR_INCLUDE_DIR}")
target_link_libraries(katana_stereo_optics_test PRIVATE d3d12 d3dcompiler)

enable_testing()
add_test(NAME xr_stereo_pair COMMAND xr_stereo_pair_test)
set_tests_properties(xr_stereo_pair PROPERTIES TIMEOUT 30)
add_test(NAME katana_dlss_stereo COMMAND katana_dlss_stereo_test)
set_tests_properties(katana_dlss_stereo PROPERTIES TIMEOUT 30)
add_test(NAME katana_stereo_optics COMMAND katana_stereo_optics_test)
set_tests_properties(katana_stereo_optics PROPERTIES TIMEOUT 30)
