cmake_minimum_required(VERSION 3.23)
project(FluxStream VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(Host apps/host/main.cpp)
add_executable(Viewer apps/viewer/main.cpp)

include(CTest)
foreach(role IN ITEMS Host Viewer)
    target_compile_definitions(${role} PRIVATE FLUXSTREAM_VERSION="${PROJECT_VERSION}")
    if(BUILD_TESTING)
        add_test(NAME startup.${role} COMMAND ${role})
        set_tests_properties(startup.${role} PROPERTIES
            PASS_REGULAR_EXPRESSION "FluxStream ${role} ${PROJECT_VERSION}"
            TIMEOUT 5)
    endif()
endforeach()
