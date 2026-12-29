cmake_minimum_required(VERSION 3.20)
project(NVSnap LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(NVSnap WIN32
    src/main.cpp
    src/config.cpp
    src/d3d_capture.cpp
    src/screenshot.cpp
    src/nvenc_encoder.cpp
    src/audio_mixer.cpp
    src/mp4_writer.cpp
    src/recorder.cpp
    src/tray_ui.cpp
    src/overlay_hud.cpp
)

target_include_directories(NVSnap PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)

target_compile_definitions(NVSnap PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    target_compile_options(NVSnap PRIVATE
        /utf-8
        /W3
        /O2
        /EHsc
        /MP
    )
    set_property(TARGET NVSnap PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

target_link_libraries(NVSnap PRIVATE
    d3d11.lib
    dxgi.lib
    mfplat.lib
    mfreadwrite.lib
    mfuuid.lib
    windowscodecs.lib
    ole32.lib
    oleaut32.lib
    uuid.lib
    winmm.lib
    avrt.lib
    shell32.lib
    comctl32.lib
    shlwapi.lib
    dwmapi.lib
    uxtheme.lib
    gdi32.lib
    gdiplus.lib
    user32.lib
)
