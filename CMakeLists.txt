cmake_minimum_required(VERSION 3.28)
project(DWOriginsVR VERSION 0.1.0 LANGUAGES C CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "DWOriginsVR requires the x64 Windows MSVC toolchain.")
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(DWORIGINSVR_ENABLE_OPENXR_DIAGNOSTICS "Start OpenXR during game diagnostics" OFF)
option(DWORIGINSVR_EXPERIMENTAL_STEREO "Build the experimental Katana alternating-eye path" OFF)
option(DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT "Build the Katana same-frame stereo development module" OFF)
option(DWORIGINSVR_SELECT_STOCK_STEREO "Select the authored Katana dual-view graph on startup" OFF)
set(DWORIGINSVR_KATANA_UNITS_PER_METRE "100.0" CACHE STRING "Experimental Katana world scale")

if(DWORIGINSVR_EXPERIMENTAL_STEREO AND DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT)
    message(FATAL_ERROR "Choose one Katana camera producer.")
endif()
if(DWORIGINSVR_SELECT_STOCK_STEREO AND NOT DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT)
    message(FATAL_ERROR "The stock two-view graph requires the same-frame development module.")
endif()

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
FetchContent_MakeAvailable(openxr minhook)
# The SDK defaults its static loader to /MD. Keep it on the same CRT as the ASI.
set_property(TARGET openxr_loader PROPERTY MSVC_RUNTIME_LIBRARY "${CMAKE_MSVC_RUNTIME_LIBRARY}")

add_library(DWOriginsVR MODULE
    src/camera_probe.cpp
    src/dxgi_hooks.cpp
    src/game_build.cpp
    src/log.cpp
    src/mod.cpp
    src/xr_blit.cpp
    src/xr_curved_hud.cpp
    src/xr_session.cpp
    src/xr_session_transfer.cpp
)
set_target_properties(DWOriginsVR PROPERTIES SUFFIX ".asi")
target_compile_definitions(DWOriginsVR PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
if(DWORIGINSVR_ENABLE_OPENXR_DIAGNOSTICS OR DWORIGINSVR_EXPERIMENTAL_STEREO OR DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT)
    target_compile_definitions(DWOriginsVR PRIVATE DWORIGINSVR_ENABLE_OPENXR_DIAGNOSTICS)
endif()
if(DWORIGINSVR_EXPERIMENTAL_STEREO OR DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT)
    FetchContent_Declare(safetyhook
        GIT_REPOSITORY https://github.com/cursey/safetyhook.git
        GIT_TAG 19223663fb8a573253ffb2e82da87cc354bf5c16
        EXCLUDE_FROM_ALL
    )
    FetchContent_MakeAvailable(safetyhook)
    target_sources(DWOriginsVR PRIVATE
        src/katana_present_source.cpp
        src/katana_stereo.cpp
    )
    target_compile_definitions(DWOriginsVR PRIVATE
        DWORIGINSVR_KATANA_PRESENT_SOURCE
        DWORIGINSVR_KATANA_UNITS_PER_METRE=${DWORIGINSVR_KATANA_UNITS_PER_METRE}
    )
    target_link_libraries(DWOriginsVR PRIVATE safetyhook::safetyhook)
endif()
if(DWORIGINSVR_EXPERIMENTAL_STEREO)
    set_target_properties(DWOriginsVR PROPERTIES SUFFIX ".afr-dev.dll")
    target_compile_definitions(DWOriginsVR PRIVATE DWORIGINSVR_EXPERIMENTAL_STEREO)
    target_sources(DWOriginsVR PRIVATE src/katana_render_trace.cpp src/katana_stereo_hooks.cpp)
endif()
if(DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT)
    set_target_properties(DWOriginsVR PROPERTIES SUFFIX ".native-dev.dll")
    target_compile_definitions(DWOriginsVR PRIVATE DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT)
    if(DWORIGINSVR_SELECT_STOCK_STEREO)
        target_compile_definitions(DWOriginsVR PRIVATE DWORIGINSVR_SELECT_STOCK_STEREO)
    endif()
    target_sources(DWOriginsVR PRIVATE
        src/katana_dlss_stereo.cpp
        src/katana_eye_capture.cpp
        src/katana_eye_graph.cpp
        src/katana_eye_output.cpp
        src/katana_eye_resources.cpp
        src/katana_eye_bindings.cpp
        src/katana_menu_state.cpp
        src/katana_native_views.cpp
        src/katana_right_slot.cpp
        src/katana_scene_registration.cpp
        src/katana_stereo_shadows_fx.cpp
        src/katana_stereo_sky.cpp
        src/katana_stereo_ui.cpp
        src/katana_stock_stereo.cpp
        src/katana_view_handoff.cpp
        src/katana_xr_resolution.cpp
        src/native_stereo_session.cpp
    )
endif()
target_compile_options(DWOriginsVR PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(DWOriginsVR PRIVATE bcrypt d3d12 d3dcompiler dxgi minhook openxr_loader)
