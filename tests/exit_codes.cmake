# Exercise the actual entry points without requiring a GPU or interactive desktop.
function(check_exit expected)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE status OUTPUT_QUIET ERROR_QUIET TIMEOUT 5)
    if(NOT "${status}" STREQUAL "${expected}")
        message(FATAL_ERROR "${ARGN} exited ${status}, expected ${expected}")
    endif()
endfunction()

check_exit(2 "${HOST}" --local-video)
check_exit(2 "${VIEWER}" --local-video)
check_exit(1 "${VIEWER}" --local-video test . invalid)
