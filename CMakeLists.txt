cmake_minimum_required(VERSION 3.28)
project(DWOriginsVR VERSION 1.0.0 LANGUAGES C CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "DWOriginsVR requires the x64 Windows MSVC toolchain.")
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(DWORIGINSVR_KATANA_UNITS_PER_METRE "100.0" CACHE STRING "Katana world scale (engine units per metre)")

include(FetchContent)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(DYNAMIC_LOADER OFF CACHE BOOL "" FORCE)
FetchContent_Declare(openxr
    GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK.git
    GIT_TAG 24a1f2b92d212501a2b1b8d30ffd53abf55fcfa8
    EXCLUDE_FROM_ALL
)
FetchContent_Declare(minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG c3fcafdc10146beb5919319d0683e44e3c30d537
    EXCLUDE_FROM_ALL
)
FetchContent_Declare(safetyhook
    GIT_REPOSITORY https://github.com/cursey/safetyhook.git
    GIT_TAG 19223663fb8a573253ffb2e82da87cc354bf5c16
    EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(openxr minhook safetyhook)
# The SDK defaults its static loader to /MD. Keep it on the same CRT as the ASI.
set_property(TARGET openxr_loader PROPERTY MSVC_RUNTIME_LIBRARY "${CMAKE_MSVC_RUNTIME_LIBRARY}")

add_library(DWOriginsVR MODULE
    src/dxgi_hooks.cpp
    src/game_build.cpp
    src/katana_asymmetric_probe.cpp
    src/katana_dlss_stereo.cpp
    src/katana_eye_bindings.cpp
    src/katana_eye_capture.cpp
    src/katana_eye_graph.cpp
    src/katana_eye_output.cpp
    src/katana_eye_resources.cpp
    src/katana_head_culling.cpp
    src/katana_menu_state.cpp
    src/katana_native_views.cpp
    src/katana_present_source.cpp
    src/katana_right_slot.cpp
    src/katana_scene_registration.cpp
    src/katana_stereo_asymmetric_fx.cpp
    src/katana_stereo_camera.cpp
    src/katana_stereo_exposure_fx.cpp
    src/katana_stereo_shadows_fx.cpp
    src/katana_stereo_sky.cpp
    src/katana_stereo_sky_math.cpp
    src/katana_stereo_ui.cpp
    src/katana_stereo_ui_math.cpp
    src/katana_stereo_ui_overhead.cpp
    src/katana_stereo_ui_packets.cpp
    src/katana_stereo_ui_ssl.cpp
    src/katana_stereo_water_fx.cpp
    src/katana_stock_stereo.cpp
    src/katana_stock_stereo_passes.cpp
    src/katana_stock_stereo_report.cpp
    src/katana_view_handoff.cpp
    src/katana_xr_resolution.cpp
    src/log.cpp
    src/mod.cpp
    src/native_stereo_session.cpp
    src/version.rc
    src/vr_launch_mode.cpp
    src/xr_blit.cpp
    src/xr_curved_hud.cpp
    src/xr_curved_hud_math.cpp
    src/xr_depth_blit.cpp
    src/xr_session.cpp
    src/xr_session_swapchains.cpp
    src/xr_session_transfer.cpp
)
set_target_properties(DWOriginsVR PROPERTIES SUFFIX ".asi")
target_compile_definitions(DWOriginsVR PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    DWORIGINSVR_KATANA_UNITS_PER_METRE=${DWORIGINSVR_KATANA_UNITS_PER_METRE}
    DWORIGINSVR_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    DWORIGINSVR_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    DWORIGINSVR_VERSION_PATCH=${PROJECT_VERSION_PATCH}
    DWORIGINSVR_VERSION_STR="${PROJECT_VERSION}"
)
target_compile_options(DWOriginsVR PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(DWOriginsVR PRIVATE advapi32 bcrypt d3d12 d3dcompiler dxgi minhook openxr_loader safetyhook::safetyhook)
