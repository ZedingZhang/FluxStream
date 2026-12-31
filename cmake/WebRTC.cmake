# The DLL and its pinned Chromium runtime are a separate GN build.
option(FLUXSTREAM_RTC "Build the native WebRTC bridge and prepare its SDK" ON)
add_library(flux_session STATIC
    apps/rtc_panel.cpp
    apps/rtc_session.cpp
    apps/host/canvas.cpp
    src/session/signaling.cpp)
target_include_directories(flux_session PUBLIC apps PRIVATE rtc_bridge)
target_link_libraries(flux_session PUBLIC flux_desktop PRIVATE ole32)
target_link_libraries(Host PRIVATE flux_session)
target_link_libraries(Viewer PRIVATE flux_session)

if(FLUXSTREAM_RTC)
    find_program(PWSH_EXECUTABLE pwsh REQUIRED)
    string(JSON gn_pin GET "${pins}" webrtc gn_revision)
    set(rtc_work "${CMAKE_CURRENT_SOURCE_DIR}/out/rtc")
    set(gn_tool "${rtc_work}/gn-${gn_pin}/gn.exe")
    set(rtc_stamp "${rtc_work}/sdk-w04/setup.stamp")
    set(bridge_dir "${rtc_work}/bridge")
    set(bridge_dll "${CMAKE_CURRENT_BINARY_DIR}/flux_rtc.dll")
    add_custom_command(OUTPUT "${rtc_stamp}"
        COMMAND "${PWSH_EXECUTABLE}" -NoProfile -File "${CMAKE_CURRENT_SOURCE_DIR}/rtc_bridge/setup.ps1"
        DEPENDS rtc_bridge/setup.ps1 deps.lock.json
        VERBATIM)
    add_custom_command(OUTPUT "${bridge_dll}"
        COMMAND "${gn_tool}" gen "${bridge_dir}" --root=.
        COMMAND "${CMAKE_MAKE_PROGRAM}" -C "${bridge_dir}" flux_rtc
        COMMAND "${CMAKE_COMMAND}" -E copy "${bridge_dir}/flux_rtc.dll" "${bridge_dll}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/rtc_bridge"
        DEPENDS "${rtc_stamp}" rtc_bridge/.gn rtc_bridge/BUILD.gn rtc_bridge/BUILDCONFIG.gn
                rtc_bridge/bridge.cc rtc_bridge/flux_rtc.h
        VERBATIM)
    add_custom_target(rtc_bridge DEPENDS "${bridge_dll}")
    add_dependencies(Host rtc_bridge)
    add_dependencies(Viewer rtc_bridge)
endif()
