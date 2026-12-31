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
    target_sources(Host PRIVATE
        apps/host/canvas.cpp
        apps/host/display.cpp
        apps/host/lab.cpp
        apps/host/readback.cpp
        src/capture/device.cpp
        src/capture/window_capture.cpp)
    target_include_directories(Host PRIVATE src)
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
    foreach(test IN ITEMS clock frame_id scheduler)
        add_test(NAME ${test} COMMAND core_tests ${test})
    endforeach()
endif()
