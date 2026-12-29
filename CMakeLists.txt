cmake_minimum_required(VERSION 3.24)
project(PaperSpace LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Windows SDK 自带的 C++/WinRT 投影头（winrt/*.h）
set(PS_WINSDK_INC "C:/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0")
include_directories("${PS_WINSDK_INC}/cppwinrt")

add_executable(PaperSpace WIN32
    src/main.cpp
    src/renderer.cpp
    src/window_watcher.cpp
    src/desktop_tiler.cpp
    src/capture_pool.cpp
    src/scene_graph.cpp
    src/crosshair_input.cpp
    src/interactor.cpp
    src/entity_bridge.cpp
    src/screenshot.cpp
    src/user_settings.cpp
    src/app.manifest
)

target_compile_options(PaperSpace PRIVATE /utf-8 /W3 /permissive-)

target_compile_definitions(PaperSpace PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
    WINVER=0x0A00 _WIN32_WINNT=0x0A00
)

target_link_libraries(PaperSpace PRIVATE
    d3d11 dxgi d3dcompiler dwmapi user32 gdi32 shell32 imm32 windowsapp ws2_32
    ole32 windowscodecs
)