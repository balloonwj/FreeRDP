# FreeRDP: A Remote Desktop Protocol Implementation
# DXGI Screen Capture Demo – Win32 standalone application
#
# Continuously captures a desktop monitor via the DXGI Desktop Duplication API
# (IDXGIOutput1::DuplicateOutput, the same API used by FreeRDP's wf_dxgi /
# win_shadow_dxgi modules) and renders the live feed into a resizable window.
#
# Requirements:
#   - Windows 8 or later  (DXGI 1.2 / IDXGIOutput1)
#   - Direct3D 11 runtime

cmake_minimum_required(VERSION 3.13)

# This target only makes sense on Windows
if(NOT WIN32)
    return()
endif()

set(MODULE_NAME "dxgi-screen-capture")

set(${MODULE_NAME}_SRCS
    dxgi_capture.cpp
)

# WIN32 flag → WinMain entry point, no console window
add_executable(${MODULE_NAME} WIN32 ${${MODULE_NAME}_SRCS})

# Require at least Windows 8 for DXGI 1.2
target_compile_definitions(${MODULE_NAME} PRIVATE
    WINVER=0x0602
    _WIN32_WINNT=0x0602
)

# System libraries: Direct3D 11, DXGI, Win32 UI, GDI
target_link_libraries(${MODULE_NAME} PRIVATE
    d3d11
    dxgi
    user32
    gdi32
)

set_property(TARGET ${MODULE_NAME} PROPERTY FOLDER "Client/Windows")

install(TARGETS ${MODULE_NAME}
    DESTINATION ${CMAKE_INSTALL_BINDIR}
    COMPONENT client
)
