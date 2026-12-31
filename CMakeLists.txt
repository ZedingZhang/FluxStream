cmake_minimum_required(VERSION 3.23)
project(FluxStream VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
    add_compile_options(/utf-8 /W4 /permissive-)
endif()

add_executable(Host apps/host/main.cpp)
add_executable(Viewer apps/viewer/main.cpp)
if(WIN32)
    # Keep the driver ABI header pinned. No import library or CUDA SDK needed.
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/deps.lock.json" pins)
    string(JSON nv_revision GET "${pins}" nvcodec revision)
    string(JSON nv_digest GET "${pins}" nvcodec header_sha256)
    set(nv_dir "${CMAKE_CURRENT_SOURCE_DIR}/out/tools/nvcodec")
    if(NOT EXISTS "${nv_dir}/nvEncodeAPI.h")
        file(MAKE_DIRECTORY "${nv_dir}")
        file(DOWNLOAD
            "https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/${nv_revision}/include/ffnvcodec/nvEncodeAPI.h"
            "${nv_dir}/nvEncodeAPI.h.download" TLS_VERIFY ON TIMEOUT 60 EXPECTED_HASH "SHA256=${nv_digest}")
        file(RENAME "${nv_dir}/nvEncodeAPI.h.download" "${nv_dir}/nvEncodeAPI.h")
    endif()
    file(SHA256 "${nv_dir}/nvEncodeAPI.h" nv_cached)
    if(NOT nv_cached STREQUAL nv_digest)
        message(FATAL_ERROR "Unexpected nvEncodeAPI.h SHA-256 in ${nv_dir}. Check deps.lock.json.")
    endif()
    target_sources(Host PRIVATE
        apps/host/canvas.cpp
        apps/host/display.cpp
        apps/host/encode_lab.cpp
        apps/host/qp_lab.cpp
        apps/host/lab.cpp
        apps/host/readback.cpp
        src/capture/device.cpp
        src/capture/window_capture.cpp
        src/video/color.cpp
        src/video/nvenc.cpp)
    target_include_directories(Host PRIVATE src "${nv_dir}")
    target_compile_definitions(Host PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(Host PRIVATE d3d11 dxgi dxguid d2d1 dwrite dwmapi windowsapp windowscodecs)
endif()

include(CTest)
foreach(role IN ITEMS Host Viewer)
    target_compile_definitions(${role} PRIVATE FLUXSTREAM_VERSION="${PROJECT_VERSION}")
    if(BUILD_TESTING)
        add_test(NAME startup.${role} COMMAND ${role} --version)
        set_tests_properties(startup.${role} PROPERTIES
            PASS_REGULAR_EXPRESSION "FluxStream ${role} ${PROJECT_VERSION}"
            TIMEOUT 30)
    endif()
endforeach()

if(BUILD_TESTING)
    add_executable(core_tests tests/core.cpp)
    target_include_directories(core_tests PRIVATE src)
    foreach(test IN ITEMS clock frame_id scheduler annex_b)
        add_test(NAME ${test} COMMAND core_tests ${test})
    endforeach()
    foreach(test IN ITEMS qp_map resources)
        add_executable(${test}_tests tests/${test}.cpp)
        target_include_directories(${test}_tests PRIVATE src)
    endforeach()
    add_test(NAME qp_map COMMAND qp_map_tests)
    add_test(NAME resource_lifetime COMMAND resources_tests)
    find_program(PWSH_EXECUTABLE pwsh)
    if(PWSH_EXECUTABLE)
        add_test(NAME qp_decision COMMAND "${PWSH_EXECUTABLE}" -NoProfile -File
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/video_checks.ps1")
    endif()
endif()
