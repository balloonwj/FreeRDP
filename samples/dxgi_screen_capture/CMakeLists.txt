# DXGI Screen Capture Viewer
# 利用 DXGI Desktop Duplication API 持续抓取屏幕并渲染到 Win32 窗口
#
# 仅在 Windows 平台编译，需要 Windows 8+ SDK（DXGI 1.2）

cmake_minimum_required(VERSION 3.13)
project(dxgi_screen_capture LANGUAGES CXX)

if(NOT WIN32)
    message(STATUS "dxgi_screen_capture: skipped (Windows only)")
    return()
endif()

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 强制要求 Windows 8+（_WIN32_WINNT=0x0602），以启用 DXGI 1.2 Desktop Duplication
add_compile_definitions(
    _WIN32_WINNT=0x0602
    WINVER=0x0602
    WIN32_LEAN_AND_MEAN
    UNICODE
    _UNICODE
)

add_executable(dxgi_screen_capture WIN32
    dxgi_capture.cpp
)

# 链接 D3D11、DXGI 以及基础 Win32 库
target_link_libraries(dxgi_screen_capture PRIVATE
    d3d11
    dxgi
    user32
    gdi32
)

# MSVC 特定设置
if(MSVC)
    # 使用 Unicode 字符集
    set_target_properties(dxgi_screen_capture PROPERTIES
        VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_compile_options(dxgi_screen_capture PRIVATE /W3 /WX-)
endif()
