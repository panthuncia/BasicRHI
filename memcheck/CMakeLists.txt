# BasicRHI::MemCheck: the memory write validation layer (rhi_memcheck_layer.h). Built with BASICRHI_ENABLE_MEMCHECK.
# Its hash kernel is compiled to SPIR-V at build time with the Vulkan SDK's DXC and embedded, so the layer needs no shader
# compiler at run time.
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/BasicRHIShaderFlags.cmake")
if(NOT BASICRHI_DXC_EXECUTABLE)
    message(FATAL_ERROR "BasicRHI memcheck: DXC not found; install the Vulkan SDK or set BASICRHI_DXC_EXECUTABLE")
endif()
set(_memcheck_gen "${CMAKE_CURRENT_BINARY_DIR}/memcheck_generated")
basicrhi_compile_spirv(OUTPUT "${_memcheck_gen}/memcheck_hash.spv"
    SOURCE "${CMAKE_CURRENT_LIST_DIR}/memcheck_hash.hlsl" ENTRY main PROFILE cs_6_6)
add_custom_command(
    OUTPUT "${_memcheck_gen}/memcheck_hash_spirv.h"
    COMMAND "${CMAKE_COMMAND}" -DINPUT=${_memcheck_gen}/memcheck_hash.spv -DOUTPUT=${_memcheck_gen}/memcheck_hash_spirv.h
        -DNAME=kMemcheckHashSpirv -P "${CMAKE_CURRENT_LIST_DIR}/EmbedBinary.cmake"
    DEPENDS "${_memcheck_gen}/memcheck_hash.spv" "${CMAKE_CURRENT_LIST_DIR}/EmbedBinary.cmake"
    COMMENT "Embedding memcheck_hash.spv"
    VERBATIM)
add_library(BasicRHIMemCheck STATIC
    "${CMAKE_CURRENT_LIST_DIR}/MemCheckLayer.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/rhi_memcheck_layer.h"
    "${CMAKE_CURRENT_LIST_DIR}/rhi_memcheck_config.h"
    "${CMAKE_CURRENT_LIST_DIR}/memcheck_hash.hlsl"
    "${_memcheck_gen}/memcheck_hash_spirv.h")
add_library(BasicRHI::MemCheck ALIAS BasicRHIMemCheck)
set_source_files_properties("${CMAKE_CURRENT_LIST_DIR}/memcheck_hash.hlsl" PROPERTIES HEADER_FILE_ONLY ON)
target_include_directories(BasicRHIMemCheck PUBLIC "${CMAKE_CURRENT_LIST_DIR}" PRIVATE "${_memcheck_gen}")
target_link_libraries(BasicRHIMemCheck PUBLIC BasicRHI PRIVATE ${BASICRHI_SPDLOG_TARGET} fmt::fmt)
target_compile_features(BasicRHIMemCheck PRIVATE cxx_std_23)
target_compile_options(BasicRHIMemCheck PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
if(MSVC)
    # Its CPU checks look at every write of every list. In a build with /Od a checked frame takes over 15 seconds.
    target_compile_options(BasicRHIMemCheck PRIVATE $<$<CONFIG:Release>:/O2>)
endif()
