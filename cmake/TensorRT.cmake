option(FLUXSTREAM_TENSORRT "Build the optional RTX text ROI plugin" OFF)
target_sources(flux_session PRIVATE src/roi/motion.cpp src/roi/stream.cpp)
target_link_libraries(flux_session PRIVATE d3dcompiler)
if(NOT FLUXSTREAM_TENSORRT)
    return()
endif()

target_compile_definitions(flux_session PRIVATE FLUXSTREAM_TENSORRT=1)
set(ai_dir "${CMAKE_CURRENT_SOURCE_DIR}/out/tools/ai")
set(trt "${ai_dir}/TensorRT-10.13.3.9")
set(cuda "${ai_dir}/cuda_cudart-windows-x86_64-12.8.90-archive")
set(cccl "${ai_dir}/cuda_cccl-windows-x86_64-12.8.90-archive")
set(nvcc "${ai_dir}/cuda_nvcc-windows-x86_64-12.8.93-archive")
foreach(dir IN ITEMS "${trt}" "${cuda}" "${cccl}" "${nvcc}")
    if(NOT IS_DIRECTORY "${dir}/include")
        message(FATAL_ERROR "Missing ${dir}. Run pwsh -File tools/setup-ai.ps1 first.")
    endif()
endforeach()

# Use the standalone CUDA redistributables with the existing x64 MSVC shell.
set(obj "${CMAKE_CURRENT_BINARY_DIR}/roi-kernels.obj")
add_custom_command(OUTPUT "${obj}"
    COMMAND "${nvcc}/bin/nvcc.exe" --use-local-env -std=c++17 -O3 -Xcompiler=/MD
            -I "${CMAKE_CURRENT_SOURCE_DIR}/src" -I "${cuda}/include" -I "${cccl}/include"
            -gencode=arch=compute_75,code=compute_75 -gencode=arch=compute_86,code=sm_86
            -c "${CMAKE_CURRENT_SOURCE_DIR}/src/roi/kernels.cu" -o "${obj}"
    DEPENDS src/roi/kernels.cu src/roi/kernels.h src/roi/policy.h src/capture/timing.h VERBATIM)
set_source_files_properties("${obj}" PROPERTIES GENERATED ON EXTERNAL_OBJECT ON)
add_library(flux_ai SHARED src/roi/backend.cpp "${obj}")
target_compile_definitions(flux_ai PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(flux_ai PRIVATE src)
target_include_directories(flux_ai SYSTEM PRIVATE "${cuda}/include" "${nvcc}/include" "${trt}/include")
target_link_libraries(flux_ai PRIVATE d3d11 d3dcompiler "${cuda}/lib/x64/cudart.lib" "${trt}/lib/nvinfer_10.lib")
set_target_properties(flux_ai PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/ai")
add_custom_command(TARGET flux_ai POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${cuda}/bin/cudart64_12.dll"
            "${trt}/lib/nvinfer_10.dll" "$<TARGET_FILE_DIR:flux_ai>" VERBATIM)
# No import dependency on CUDA or TensorRT in either executable.
add_dependencies(Host flux_ai)
if(BUILD_TESTING)
    add_executable(roi_gpu_probe tests/roi_gpu.cpp)
    target_link_libraries(roi_gpu_probe PRIVATE flux_ai flux_desktop)
    set_target_properties(roi_gpu_probe PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/ai")
endif()
