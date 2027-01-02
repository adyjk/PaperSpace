cmake_minimum_required(VERSION 3.24)
project(PaperSpace LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Windows SDK 自带的 C++/WinRT 投影头（winrt/*.h）。
# 默认自动探测；也可手动指定 -DPS_WINSDK_INC=".../Windows Kits/10/Include/<版本>"。
set(PS_WINSDK_INC "" CACHE PATH "Windows SDK include root containing cppwinrt/")

if(NOT PS_WINSDK_INC)
    # 1) 开发者命令行/VS 环境：WindowsSdkDir + WindowsSDKVersion
    if(DEFINED ENV{WindowsSdkDir} AND DEFINED ENV{WindowsSDKVersion})
        set(_ps_sdk_try "$ENV{WindowsSdkDir}Include/$ENV{WindowsSDKVersion}")
        file(TO_CMAKE_PATH "${_ps_sdk_try}" _ps_sdk_try)
        string(REGEX REPLACE "/+$" "" _ps_sdk_try "${_ps_sdk_try}")
        if(EXISTS "${_ps_sdk_try}/cppwinrt/winrt/base.h")
            set(PS_WINSDK_INC "${_ps_sdk_try}")
        endif()
    endif()
endif()

if(NOT PS_WINSDK_INC)
    # 2) 扫描已安装的 Windows 10/11 SDK，取版本号最大的（需含 cppwinrt 头）
    set(_ps_sdk_roots "")
    if(DEFINED ENV{SystemDrive})
        list(APPEND _ps_sdk_roots
            "$ENV{SystemDrive}/Program Files (x86)/Windows Kits/10/Include"
            "$ENV{SystemDrive}/Program Files/Windows Kits/10/Include")
    else()
        list(APPEND _ps_sdk_roots
            "C:/Program Files (x86)/Windows Kits/10/Include"
            "C:/Program Files/Windows Kits/10/Include")
    endif()
    set(_ps_sdk_candidates "")
    foreach(_root IN LISTS _ps_sdk_roots)
        file(GLOB _dirs LIST_DIRECTORIES true "${_root}/*")
        foreach(_dir IN LISTS _dirs)
            if(EXISTS "${_dir}/cppwinrt/winrt/base.h")
                file(TO_CMAKE_PATH "${_dir}" _dir_cmake)
                list(APPEND _ps_sdk_candidates "${_dir_cmake}")
            endif()
        endforeach()
    endforeach()
    if(_ps_sdk_candidates)
        list(SORT _ps_sdk_candidates COMPARE NATURAL ORDER DESCENDING)
        list(GET _ps_sdk_candidates 0 PS_WINSDK_INC)
    endif()
endif()

if(NOT PS_WINSDK_INC OR NOT EXISTS "${PS_WINSDK_INC}/cppwinrt/winrt/base.h")
    message(FATAL_ERROR
        "未找到 Windows SDK 的 C++/WinRT 头文件（cppwinrt/winrt/base.h）。"
        "请安装 Windows 10/11 SDK（Visual Studio Installer 里勾选 Windows SDK），"
        "或用 -DPS_WINSDK_INC=<Windows Kits\\10\\Include\\<版本>> 指定。"
        "当前 PS_WINSDK_INC='${PS_WINSDK_INC}'")
endif()
message(STATUS "PaperSpace: Windows SDK = ${PS_WINSDK_INC}")

add_executable(PaperSpace WIN32
    src/main.cpp
    src/renderer.cpp
    src/window_watcher.cpp
    src/desktop_tiler.cpp
    src/capture_pool.cpp
    src/scene_graph.cpp
    src/crosshair_input.cpp
    src/interactor.cpp
    src/model_adapter.cpp
    src/entity_bridge.cpp
    src/touch_ws.cpp
    src/screenshot.cpp
    src/user_settings.cpp
    src/app.manifest
)

target_include_directories(PaperSpace PRIVATE "${PS_WINSDK_INC}/cppwinrt")

target_compile_options(PaperSpace PRIVATE /utf-8 /W3 /permissive-)

target_compile_definitions(PaperSpace PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
    WINVER=0x0A00 _WIN32_WINNT=0x0A00
)

target_link_libraries(PaperSpace PRIVATE
    d3d11 dxgi d3dcompiler dwmapi user32 gdi32 shell32 imm32 windowsapp ws2_32
    ole32 oleaut32 uuid propsys windowscodecs
)
