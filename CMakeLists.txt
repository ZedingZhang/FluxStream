cmake_minimum_required(VERSION 3.23)
project(FluxStream VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
    add_compile_options(/utf-8 /W4 /permissive-)
endif()

include(CTest)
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
    add_library(flux_desktop STATIC
        src/capture/device.cpp
        src/capture/timing.cpp
        src/session/pipe.cpp
        src/session/startup.cpp
        src/video/display.cpp
        src/video/readback.cpp)
    target_include_directories(flux_desktop PUBLIC src)
    target_compile_definitions(flux_desktop PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(flux_desktop PUBLIC d3d11 dxgi dxguid d2d1 dwrite dwmapi windowsapp windowscodecs advapi32)
    include(cmake/FFmpeg.cmake)
    include(cmake/WebRTC.cmake)
    include(cmake/TensorRT.cmake)
    if(FLUXSTREAM_RTC AND FLUXSTREAM_TENSORRT)
        add_executable(quality_replay apps/host/quality_replay.cpp)
        target_include_directories(quality_replay PRIVATE rtc_bridge)
        target_link_libraries(quality_replay PRIVATE flux_session)
        add_dependencies(quality_replay rtc_bridge flux_ai)
    endif()
    target_sources(Viewer PRIVATE apps/viewer/rtc_receiver.cpp)
    target_include_directories(Viewer PRIVATE rtc_bridge)
    target_link_libraries(Viewer PRIVATE flux_decoder)
    target_sources(Host PRIVATE
        apps/host/encode_lab.cpp
        apps/host/local_video.cpp
        apps/host/rtc_capture.cpp
        apps/host/qp_lab.cpp
        apps/host/quality_lab.cpp
        apps/host/path_lab.cpp
        apps/host/lab.cpp
        src/capture/window_capture.cpp)
    target_include_directories(Host PRIVATE "${nv_dir}")
    target_link_libraries(Host PRIVATE flux_desktop)
endif()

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
    add_executable(roi_tests tests/roi.cpp)
    target_include_directories(roi_tests PRIVATE src)
    foreach(test IN ITEMS roi_age ai_fallback device_reset)
        add_test(NAME ${test} COMMAND roi_tests ${test})
    endforeach()

    add_executable(render_recovery_tests tests/render_recovery.cpp)
    target_include_directories(render_recovery_tests PRIVATE src)
    add_test(NAME device_reset.render_recovery COMMAND render_recovery_tests)

    add_executable(input_tests tests/input.cpp src/session/input.cpp)
    target_include_directories(input_tests PRIVATE src)
    foreach(test IN ITEMS input coordinate focus stale_event)
        add_test(NAME ${test} COMMAND input_tests ${test})
    endforeach()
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
    if(WIN32)
        add_executable(pipe_tests tests/pipe.cpp)
        target_link_libraries(pipe_tests PRIVATE flux_desktop)
        add_test(NAME pipe COMMAND pipe_tests)
        add_executable(decoder_tests tests/decoder.cpp)
        target_link_libraries(decoder_tests PRIVATE flux_decoder)
        add_test(NAME decoder COMMAND decoder_tests)
        # Opt-in hardware check against an existing synthetic document stream.
        add_executable(decoder_pressure_tests EXCLUDE_FROM_ALL tests/decoder_pressure.cpp apps/viewer/rtc_receiver.cpp)
        target_include_directories(decoder_pressure_tests PRIVATE apps rtc_bridge)
        target_link_libraries(decoder_pressure_tests PRIVATE flux_decoder)
        add_executable(roi_loader_tests tests/roi_loader.cpp)
        target_link_libraries(roi_loader_tests PRIVATE flux_session)
        add_test(NAME ai_fallback.loader COMMAND roi_loader_tests)
        set_tests_properties(ai_fallback.loader PROPERTIES TIMEOUT 5)
        add_executable(startup_tests tests/startup.cpp)
        target_link_libraries(startup_tests PRIVATE flux_desktop)
        add_test(NAME startup.trace COMMAND startup_tests)
        add_executable(timestamp_tests tests/timestamp.cpp)
        target_link_libraries(timestamp_tests PRIVATE flux_desktop)
        add_test(NAME timestamp COMMAND timestamp_tests)
        add_test(NAME pipe.error_exit COMMAND "${CMAKE_COMMAND}"
            "-DVIEWER=$<TARGET_FILE:Viewer>" "-DHOST=$<TARGET_FILE:Host>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/exit_codes.cmake")
        set_tests_properties(pipe decoder timestamp PROPERTIES TIMEOUT 25)
        add_executable(signaling_tests tests/signaling.cpp)
        target_link_libraries(signaling_tests PRIVATE flux_session)
        foreach(test IN ITEMS signaling candidate session_state)
            add_test(NAME ${test} COMMAND signaling_tests ${test})
            set_tests_properties(${test} PROPERTIES TIMEOUT 20)
        endforeach()
    endif()
    find_program(PWSH_EXECUTABLE pwsh)
    if(PWSH_EXECUTABLE AND WIN32)
        add_test(NAME startup.launcher COMMAND "${PWSH_EXECUTABLE}" -NoProfile -File
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/startup.ps1")
        set_tests_properties(startup.launcher PROPERTIES TIMEOUT 35)
        add_test(NAME quality_runtime COMMAND "${PWSH_EXECUTABLE}" -NoProfile -File
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/setup-quality.ps1")
        set_tests_properties(quality_runtime PROPERTIES FIXTURES_SETUP quality_env TIMEOUT 900)
        foreach(test IN ITEMS roi_bounds frame_join ocr_metric bitrate_pair)
            # Resolve Python at test time, after the fixture has installed it.
            add_test(NAME ${test} COMMAND "${CMAKE_COMMAND}" -E env
                "${CMAKE_CURRENT_SOURCE_DIR}/out/tools/quality/python/python.exe" -B -X utf8
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/quality.py" "Quality.test_${test}")
            set_tests_properties(${test} PROPERTIES FIXTURES_REQUIRED quality_env TIMEOUT 45)
        endforeach()
    endif()
    if(PWSH_EXECUTABLE)
        add_test(NAME input_metrics COMMAND "${PWSH_EXECUTABLE}" -NoProfile -File
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/input_metrics.ps1")
        add_test(NAME rtc_gpu_metrics COMMAND "${PWSH_EXECUTABLE}" -NoProfile -File
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/rtc_gpu.ps1")
        add_test(NAME qp_decision COMMAND "${PWSH_EXECUTABLE}" -NoProfile -File
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/video_checks.ps1")
    endif()
endif()
