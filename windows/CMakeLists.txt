cmake_minimum_required(VERSION 3.20)
project(CloudeCam CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
if(MSVC)
    add_compile_options(/utf-8 /MP)
endif()
add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

include(FetchContent)
FetchContent_Declare(
    imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.93.1.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(imgui)

set(STB_DIR "${CMAKE_BINARY_DIR}/stb")
file(MAKE_DIRECTORY "${STB_DIR}")
function(fetch_stb_header fname url1 url2)
    set(dest "${STB_DIR}/${fname}")
    if(EXISTS "${dest}")
        file(SIZE "${dest}" fsz)
        if(fsz LESS 10000)
            file(REMOVE "${dest}")
        endif()
    endif()
    if(NOT EXISTS "${dest}")
        foreach(try_url IN ITEMS "${url1}" "${url2}")
            foreach(attempt 1 2)
                file(DOWNLOAD "${try_url}" "${dest}" TLS_VERIFY ON TIMEOUT 30 STATUS dl_status)
                list(GET dl_status 0 dl_code)
                list(GET dl_status 1 dl_msg)
                if(dl_code EQUAL 0)
                    file(SIZE "${dest}" fsz)
                    if(NOT fsz LESS 10000)
                        return()
                    endif()
                endif()
                file(REMOVE "${dest}")
                message(STATUS "Retry downloading ${fname} from ${try_url} (${dl_msg})")
            endforeach()
        endforeach()
        message(FATAL_ERROR "Failed to download ${fname} from all mirrors")
    endif()
endfunction()
fetch_stb_header("stb_image.h"
    "https://raw.githubusercontent.com/nothings/stb/master/stb_image.h"
    "https://cdn.jsdelivr.net/gh/nothings/stb@master/stb_image.h")
fetch_stb_header("stb_image_write.h"
    "https://raw.githubusercontent.com/nothings/stb/master/stb_image_write.h"
    "https://cdn.jsdelivr.net/gh/nothings/stb@master/stb_image_write.h")

add_library(cloudecam_vcam SHARED vcam/vcam_source.cpp vcam/vcam.def)
target_include_directories(cloudecam_vcam PRIVATE src)
target_link_libraries(cloudecam_vcam PRIVATE mfplat mfuuid ws2_32 advapi32 ole32 uuid winmm)

add_executable(CloudeCam WIN32
    src/main.cpp
    src/app.manifest
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(CloudeCam PRIVATE src ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends ${STB_DIR})
target_link_libraries(CloudeCam PRIVATE
    d3d11 dxgi d3dcompiler
    mf mfplat mfreadwrite mfuuid mfsensorgroup wmcodecdspuuid
    ws2_32 ole32 shell32 user32 gdi32 advapi32 uuid dnsapi iphlpapi dwmapi comdlg32 winmm avrt
)

# Regression unit tests (run via ctest)
enable_testing()
add_executable(cloudecam_tests
    tests/cloudecam_tests.cpp
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
)
target_include_directories(cloudecam_tests PRIVATE src ${imgui_SOURCE_DIR} ${STB_DIR})
target_link_libraries(cloudecam_tests PRIVATE ws2_32 user32 gdi32 shell32)
add_test(NAME cloudecam_tests COMMAND cloudecam_tests)

# Test-only CI UI screenshot harness (uses D3D11 WARP + production studio_ui.h; NOT shipped)
add_executable(cloudecam_ui_shot
    tests/ui_screenshots.cpp
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(cloudecam_ui_shot PRIVATE src ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends ${STB_DIR})
target_link_libraries(cloudecam_ui_shot PRIVATE d3d11 dxgi d3dcompiler ws2_32 user32 gdi32 shell32)
