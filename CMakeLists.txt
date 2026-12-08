cmake_minimum_required(VERSION 3.20)
project(CSPPaletea VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /utf-8 /EHsc)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
else()
    add_compile_options(-Wall -Wextra -O2)
endif()

# 0. Cross-platform Multi-Room Server (Windows & Linux, zero third-party dependencies)
add_executable(CSPPaleteaServer
    src/core/protocol.cpp
    src/core/canvas_engine.cpp
    src/core/room_server.cpp
    src/core/multi_room_server.cpp
    src/server/main_server.cpp
)
target_include_directories(CSPPaleteaServer PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
if(WIN32)
    target_link_libraries(CSPPaleteaServer PRIVATE ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(CSPPaleteaServer PRIVATE Threads::Threads)
endif()
set_target_properties(CSPPaleteaServer PROPERTIES
    OUTPUT_NAME "csp-paletea-drawpile-server"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
if(WIN32)
    add_custom_command(TARGET CSPPaleteaServer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/start-csp-paletea-drawpile-server.cmd"
            "$<TARGET_FILE_DIR:CSPPaleteaServer>"
    )
endif()

if(WIN32)
# Resolve external CSP Smooth Color Adjustment dependency (env CSP_SMOOTH_COLOR_ROOT or local third_party fallback)
set(_default_smooth_color_root "${CMAKE_CURRENT_SOURCE_DIR}/third_party/CSP-Smooth-Color")
if(DEFINED ENV{CSP_SMOOTH_COLOR_ROOT} AND NOT "$ENV{CSP_SMOOTH_COLOR_ROOT}" STREQUAL "")
    set(_default_smooth_color_root "$ENV{CSP_SMOOTH_COLOR_ROOT}")
endif()
set(CSP_SMOOTH_COLOR_ROOT "${_default_smooth_color_root}" CACHE PATH "Path to ClipStudioPaint-Smooth-Color-Adjustment source root")
if(NOT EXISTS "${CSP_SMOOTH_COLOR_ROOT}/CSPMOD/CustomAdjustmentLayerLocator.cpp")
    message(FATAL_ERROR "CSP_SMOOTH_COLOR_ROOT not found at '${CSP_SMOOTH_COLOR_ROOT}'. Set -DCSP_SMOOTH_COLOR_ROOT=... or env CSP_SMOOTH_COLOR_ROOT.")
endif()

# 1. Core library (Protocol, CanvasEngine, RoomServer, MultiRoomServer, RoomClient, FileSyncBridge, HookEngine)
add_library(csp_paletea_core STATIC
    src/core/protocol.cpp
    src/core/net_utils.cpp
    src/core/canvas_engine.cpp
    src/core/shared_layer_undo_guard.cpp
    src/core/room_server.cpp
    src/core/multi_room_server.cpp
    src/core/room_client.cpp
    src/core/file_sync_bridge.cpp
    src/hook/csp_hook_engine.cpp
    src/hook/csp_native_bridge.cpp
    src/hook/csp_direct_raster_bridge.cpp
    src/hook/csp_live_render_layer.cpp
    src/hook/csp_process_bridge.cpp
    "${CSP_SMOOTH_COLOR_ROOT}/CSPMOD/CustomAdjustmentLayerLocator.cpp"
    "${CSP_SMOOTH_COLOR_ROOT}/Common/src/json/json_value.cpp"
    "${CSP_SMOOTH_COLOR_ROOT}/Common/src/json/json_reader.cpp"
    "${CSP_SMOOTH_COLOR_ROOT}/Common/src/json/json_writer.cpp"
)
target_include_directories(csp_paletea_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    "${CSP_SMOOTH_COLOR_ROOT}/Common/FilterPlugIn"
    "${CSP_SMOOTH_COLOR_ROOT}/CSPMOD"
    "${CSP_SMOOTH_COLOR_ROOT}/Common/include"
)
target_link_libraries(csp_paletea_core PUBLIC
    ws2_32
    iphlpapi
    user32
)

# 2. CSP Plugin DLL (Loads into CSP PlugIn/PAINT/ and also used by standalone multi-client launcher)
add_library(CSPPaleteaPlugin SHARED
    src/ui/plugin_ui.cpp
    src/ui/plugin_ui_cursor.cpp
    src/ui/plugin_ui_direct_sync.cpp
    src/ui/plugin_ui_session.cpp
    src/plugin/csp_plugin_dll.cpp
    src/plugin/csp_plugin.def
)
target_include_directories(CSPPaleteaPlugin PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    "${CSP_SMOOTH_COLOR_ROOT}/Common/FilterPlugIn"
)
target_link_libraries(CSPPaleteaPlugin PRIVATE
    csp_paletea_core
    user32
    gdi32
    gdiplus
    comdlg32
    comctl32
    shell32
    ole32
    ws2_32
)
set_target_properties(CSPPaleteaPlugin PROPERTIES
    OUTPUT_NAME "CSPPaleteaPlugin"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
)

# 3. Standalone Multi-Client Test Launcher (loads CSPPaleteaPlugin.dll so 2+ windows can test locally)
add_executable(CSPPaleteaClient WIN32
    src/host/main_client.cpp
)
target_include_directories(CSPPaleteaClient PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(CSPPaleteaClient PRIVATE
    user32
)
set_target_properties(CSPPaleteaClient PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# 4. Automated Multi-Peer & Triglav ABI Verification Tests
add_executable(csp_paletea_tests
    tests/test_multi_peer.cpp
)
target_include_directories(csp_paletea_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(csp_paletea_tests PRIVATE
    csp_paletea_core
)
set_target_properties(csp_paletea_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
endif()
