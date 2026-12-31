# The CLI-only package used for offline scoring has no import libraries.
string(JSON ff_version GET "${pins}" ffmpeg version)
string(JSON ff_hash GET "${pins}" ffmpeg windows_shared_sha256)
set(ff_name "ffmpeg-${ff_version}-full_build-shared")
set(ff_archive "${CMAKE_CURRENT_SOURCE_DIR}/out/tools/${ff_name}.zip")
if(NOT EXISTS "${ff_archive}")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/out/tools")
    file(DOWNLOAD
        "https://github.com/GyanD/codexffmpeg/releases/download/${ff_version}/${ff_name}.zip"
        "${ff_archive}.part" TLS_VERIFY ON TIMEOUT 300 SHOW_PROGRESS
        EXPECTED_HASH "SHA256=${ff_hash}")
    file(RENAME "${ff_archive}.part" "${ff_archive}")
endif()
file(SHA256 "${ff_archive}" ff_cached)
if(NOT ff_cached STREQUAL ff_hash)
    message(FATAL_ERROR "Unexpected FFmpeg archive SHA-256. Check ${ff_archive} against deps.lock.json.")
endif()

set(ff_root "${CMAKE_CURRENT_BINARY_DIR}/_deps/${ff_name}")
file(ARCHIVE_EXTRACT INPUT "${ff_archive}" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/_deps"
    PATTERNS "${ff_name}/include/*" "${ff_name}/lib/avcodec.lib" "${ff_name}/lib/avutil.lib"
             "${ff_name}/bin/avcodec-63.dll" "${ff_name}/bin/avutil-61.dll" "${ff_name}/bin/swresample-7.dll")
foreach(dll IN ITEMS avcodec-63 avutil-61 swresample-7)
    configure_file("${ff_root}/bin/${dll}.dll" "${CMAKE_CURRENT_BINARY_DIR}/${dll}.dll" COPYONLY)
endforeach()
add_library(flux_decoder STATIC src/video/decoder.cpp)
target_include_directories(flux_decoder SYSTEM PRIVATE "${ff_root}/include")
target_link_libraries(flux_decoder PUBLIC flux_desktop PRIVATE
    "${ff_root}/lib/avcodec.lib" "${ff_root}/lib/avutil.lib")
