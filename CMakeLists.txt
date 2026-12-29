cmake_minimum_required(VERSION 3.16)
project(BasicRHI VERSION 1.0.0 LANGUAGES CXX)

# Require C++17
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(GNUInstallDirs)

option(BASICRHI_ENABLE_STREAMLINE "Enable Streamline integration in BasicRHI" ON)
option(BASICRHI_ENABLE_PIX "Enable PIX integration in BasicRHI" ON)
option(BASICRHI_ENABLE_RESHAPE "Enable GPU-Reshape debug instrumentation scaffolding in BasicRHI" OFF)
option(BASICRHI_ENABLE_TRACY_GPU_PROFILING "Enable Tracy GPU timeline support in BasicRHI" ON)
option(BASICRHI_ENABLE_TRACY_CPU_PROFILING "Enable Tracy CPU recording zones in BasicRHI" OFF)
option(BASICRHI_ENABLE_D3D12 "Build the D3D12 backend" ON)
option(BASICRHI_ENABLE_VULKAN "Build the Vulkan backend" OFF)
option(BASICRHI_ENABLE_IMGUI "Build ImGui instrumentation widgets" OFF)
option(BASICRHI_BUILD_TESTS "Build BasicRHI smoke tests" OFF)
# Memory write validation (rhi_memcheck.h, memcheck/): the BasicRHI::MemCheck layer library. Off builds none of it, and
# rhi::memcheck::Active() is a constant null.
option(BASICRHI_ENABLE_MEMCHECK "Build the memory write validation layer (BasicRHI::MemCheck)" OFF)
# The memory tap (rhi_memory_tap.h): reports placements, frees and what each submission touches to a host. Off compiles all of it
# out: no call, no branch and no data in resources and lists.
option(BASICRHI_ENABLE_MEMORY_TAP "Build the memory tap (rhi::MemoryTap)" OFF)
# Pass captures on D3D12 (rhi_interop.h, BeginPassCapture): dumps one pass for a replay outside the host. Off compiles it out.
option(BASICRHI_ENABLE_PASS_CAPTURE "Build D3D12 pass captures" OFF)
set(BASICRHI_STREAMLINE_HEADERS_DIR "" CACHE PATH "Optional directory containing Streamline headers")
set(BASICRHI_PIX_HEADERS_DIR "" CACHE PATH "Optional directory containing PIX headers")

find_package(spdlog CONFIG REQUIRED)
# Hosts that link the compiled spdlog library (SPDLOG_COMPILED_LIB) must set this to spdlog::spdlog,
# otherwise the header-only definitions compiled into BasicRHI collide with theirs at link time.
set(BASICRHI_SPDLOG_TARGET "spdlog::spdlog_header_only" CACHE STRING "spdlog target linked by BasicRHI")
find_package(fmt CONFIG REQUIRED)
# vcpkg's fmt and spdlog, built with cl, pass cl's options (/Zc:...) on to whoever links them. clang++ with the GNU driver reads those as
# file names, and behaves as they ask anyway. A host's own fmt or spdlog, built from source, is left alone.
if(NOT MSVC AND CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    foreach(_package_target fmt::fmt fmt::fmt-header-only spdlog::spdlog spdlog::spdlog_header_only)
        set(_package_imported FALSE)
        if(TARGET ${_package_target})
            get_target_property(_package_imported ${_package_target} IMPORTED)
        endif()
        if(_package_imported)
            get_target_property(_package_options ${_package_target} INTERFACE_COMPILE_OPTIONS)
            if(_package_options)
                list(FILTER _package_options EXCLUDE REGEX "^/")
                set_property(TARGET ${_package_target} PROPERTY INTERFACE_COMPILE_OPTIONS "${_package_options}")
            endif()
        endif()
    endforeach()
endif()
# D3D12 types also back the shared allocator and format helpers; off Windows, DirectX-Headers
# supplies them (and its WSL adapter the Win32 scalar types).
if(BASICRHI_ENABLE_D3D12 OR NOT WIN32)
    find_package(DirectX-Headers CONFIG REQUIRED)
endif()
if(BASICRHI_ENABLE_VULKAN)
    find_package(Vulkan REQUIRED)
    find_package(volk CONFIG QUIET)
    if(NOT TARGET volk::volk)
        # A renderer host can import vulkan-1 through other SDKs while also
        # using Volk's writable vk* dispatch globals.  Keep those symbols in
        # Volk's C++ namespace so the linker cannot bind them to loader import
        # thunks in a mixed D3D12/Vulkan executable.
        set(VOLK_NAMESPACE ON CACHE BOOL "Use C++ namespace for vk* functions" FORCE)
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../volk" "${CMAKE_CURRENT_BINARY_DIR}/_deps/volk" EXCLUDE_FROM_ALL)
    endif()
    if(WIN32 AND TARGET volk)
        target_compile_definitions(volk PRIVATE VK_USE_PLATFORM_WIN32_KHR)
    endif()
endif()
if(BASICRHI_ENABLE_IMGUI)
    find_package(imgui CONFIG REQUIRED)
endif()
if(BASICRHI_ENABLE_TRACY_GPU_PROFILING OR BASICRHI_ENABLE_TRACY_CPU_PROFILING)
    find_package(Tracy REQUIRED CONFIG)
endif()
if(COMMAND basicrenderer_use_release_library_for_debug)
    basicrenderer_use_release_library_for_debug(fmt::fmt)
    if(BASICRHI_ENABLE_TRACY_GPU_PROFILING OR BASICRHI_ENABLE_TRACY_CPU_PROFILING)
        basicrenderer_use_release_library_for_debug(Tracy::TracyClient)
    endif()
endif()
if(BASICRHI_ENABLE_IMGUI AND TARGET imgui::imgui)
    set_property(TARGET imgui::imgui PROPERTY INTERFACE_LINK_LIBRARIES "")
endif()

set(_basicrhi_streamline_available OFF)
set(_basicrhi_pix_available OFF)
set(_basicrhi_reshape_available OFF)
set(_basicrhi_streamline_manual_include "")
set(_basicrhi_pix_manual_include "")

if(BASICRHI_ENABLE_RESHAPE)
    if(TARGET GRS.Backends.DX12.Layer OR TARGET GRS.Backends.Vulkan.Layer)
        set(_basicrhi_reshape_available ON)
        message(STATUS "BasicRHI: GPU-Reshape runtime resolved from in-tree GPU-Reshape targets")
    else()
        message(WARNING "BasicRHI: BASICRHI_ENABLE_RESHAPE was requested, but GPU-Reshape targets are unavailable. ReShape support will be disabled.")
    endif()
endif()

if(BASICRHI_ENABLE_STREAMLINE)
    if(NOT TARGET Streamline::headers)
        find_package(Streamline CONFIG QUIET)
    endif()

    if(TARGET Streamline::headers)
        set(_basicrhi_streamline_available ON)
        message(STATUS "BasicRHI: Streamline headers resolved via target Streamline::headers")
    elseif(EXISTS "${BASICRHI_STREAMLINE_HEADERS_DIR}/sl.h")
        set(_basicrhi_streamline_available ON)
        set(_basicrhi_streamline_manual_include "${BASICRHI_STREAMLINE_HEADERS_DIR}")
        message(STATUS "BasicRHI: Streamline headers resolved from BASICRHI_STREAMLINE_HEADERS_DIR=${BASICRHI_STREAMLINE_HEADERS_DIR}")
    else()
        message(WARNING "BasicRHI: Streamline headers were not found. Disabling Streamline support. Set BASICRHI_STREAMLINE_HEADERS_DIR to override.")
    endif()
endif()

if(BASICRHI_ENABLE_PIX)
    if(NOT TARGET Pix::headers)
        find_package(Pix CONFIG QUIET)
    endif()

    if(TARGET Pix::headers)
        set(_basicrhi_pix_available ON)
        message(STATUS "BasicRHI: PIX headers resolved via target Pix::headers")
    elseif(EXISTS "${BASICRHI_PIX_HEADERS_DIR}/pix3.h")
        set(_basicrhi_pix_available ON)
        set(_basicrhi_pix_manual_include "${BASICRHI_PIX_HEADERS_DIR}")
        message(STATUS "BasicRHI: PIX headers resolved from BASICRHI_PIX_HEADERS_DIR=${BASICRHI_PIX_HEADERS_DIR}")
    else()
        message(WARNING "BasicRHI: PIX headers were not found. Disabling PIX support. Set BASICRHI_PIX_HEADERS_DIR to override.")
    endif()
endif()

# Build a static library for now.
add_library(BasicRHI STATIC 
    "rhi_c.h"
    "rhi_interop.h" 
    "rhi_reshape_shared.h"
    "rhi_dx12.h"  
    "rhi_vulkan.h"
    "rhi_interop_dx12.h" 
    "resource_states.h" 
    "rhi_helpers.h" 
    "rhi_interop_dx12.cpp" 
    "rhi_conversions_dx12.h" 
    "rhi_debug.h"
    "rhi_colors.h"
    "rhi_notes.h"
    "rhi_allocator.h" 
    "rhi_allocator.cpp" "rhi_feature_info.h" "rhi_dx12_casting.h"
    "rhi_pipeline_cache.h" "rhi_pipeline_cache_files.h" "rhi_pipeline_cache_files.cpp" "rhi_deferred_free.h" "rhi_dx12_agility.h")

target_compile_options(BasicRHI PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/WX>)
target_compile_options(BasicRHI PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
# rhi_vulkan.cpp is past the default section limit in Debug builds.
target_compile_options(BasicRHI PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/bigobj>)
target_compile_options(BasicRHI PRIVATE $<$<CXX_COMPILER_ID:Clang>:
    -Wno-error=switch
    -Wno-error=reorder-ctor
    -Wno-error=unused-variable
    -Wno-error=unused-but-set-variable
    -Wno-error=unused-function
    -Wno-error=misleading-indentation
    -Wno-error=nonportable-include-path
>)
add_library(BasicRHI::BasicRHI ALIAS BasicRHI)

if(BASICRHI_ENABLE_MEMCHECK)
    add_subdirectory(memcheck)
endif()

if(BASICRHI_ENABLE_IMGUI)
    target_sources(BasicRHI PRIVATE rhi_imgui_widgets.cpp ImGuiColorTextEdit/TextEditor.cpp)
    target_link_libraries(BasicRHI PUBLIC imgui::imgui)
endif()

if(WIN32 AND BASICRHI_ENABLE_VULKAN)
    target_compile_definitions(BasicRHI PUBLIC VK_USE_PLATFORM_WIN32_KHR)
endif()

if(_basicrhi_streamline_available)
    if(TARGET Streamline::headers)
        target_link_libraries(BasicRHI PRIVATE Streamline::headers)
    else()
        target_include_directories(BasicRHI PRIVATE "${_basicrhi_streamline_manual_include}")
    endif()
endif()

if(_basicrhi_pix_available)
    if(TARGET Pix::headers)
        target_link_libraries(BasicRHI PUBLIC Pix::headers)
    else()
        target_include_directories(BasicRHI PUBLIC "${_basicrhi_pix_manual_include}")
    endif()
endif()

if(_basicrhi_reshape_available)
    set(_basicrhi_reshape_source_root "${CMAKE_CURRENT_LIST_DIR}/../GPU-Reshape/Source")
    get_filename_component(
        _basicrhi_reshape_binary_root
        "${CMAKE_CURRENT_BINARY_DIR}/../GPU-Reshape/Source"
        ABSOLUTE
    )
    set(_basicrhi_reshape_common_include_dirs
        "${_basicrhi_reshape_source_root}/Features/Descriptor/Backend/Include"
        "${_basicrhi_reshape_binary_root}/Features/Descriptor/Backend/Include"
        "${_basicrhi_reshape_source_root}/Features/ResourceBounds/Backend/Include"
        "${_basicrhi_reshape_binary_root}/Features/ResourceBounds/Backend/Include"
        "${_basicrhi_reshape_source_root}/Libraries/Backend/Include"
        "${_basicrhi_reshape_binary_root}/Libraries/Backend/Include"
        "${_basicrhi_reshape_source_root}/Libraries/Message/Include"
        "${_basicrhi_reshape_binary_root}/Libraries/Message/Include"
        "${_basicrhi_reshape_source_root}/Libraries/Common/Include"
        "${_basicrhi_reshape_source_root}/Libraries/Bridge/Include"
        "${_basicrhi_reshape_binary_root}/Libraries/Bridge/Include"
        "${_basicrhi_reshape_source_root}/Services/HostResolver/Include"
        "${CMAKE_BINARY_DIR}/External/include"
        "${CMAKE_CURRENT_LIST_DIR}/../GPU-Reshape/ThirdParty/MD5/Include"
    )
    set(_basicrhi_reshape_dx12_include_dirs
        "${_basicrhi_reshape_source_root}/Backends/DX12/Layer/Include"
        "${_basicrhi_reshape_binary_root}/Backends/DX12/Layer/Include"
    )
    set(_basicrhi_reshape_vulkan_include_dirs
        "${_basicrhi_reshape_source_root}/Backends/Vulkan/Layer/Include"
        "${_basicrhi_reshape_binary_root}/Backends/Vulkan/Layer/Include"
    )
    get_target_property(_basicrhi_fmt_include_dirs fmt::fmt INTERFACE_INCLUDE_DIRECTORIES)

    if(_basicrhi_fmt_include_dirs)
        target_include_directories(BasicRHI BEFORE PRIVATE ${_basicrhi_fmt_include_dirs})
    endif()
    if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET AND
       EXISTS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/include/fmt")
        # ReShape ships fmt 8 in External/include while the host's spdlog is
        # configured against vcpkg's fmt. Put the host dependency root first
        # for BasicRHI translation units that necessarily include both APIs.
        # Use a dedicated overlay so CMake does not de-duplicate the same vcpkg
        # include directory later as a SYSTEM dependency and lose the ordering.
        set(_basicrhi_host_fmt_overlay "${CMAKE_CURRENT_BINARY_DIR}/HostFmtInclude")
        file(REMOVE_RECURSE "${_basicrhi_host_fmt_overlay}/fmt")
        file(COPY "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/include/fmt"
            DESTINATION "${_basicrhi_host_fmt_overlay}")
        target_include_directories(BasicRHI BEFORE PRIVATE
            "${_basicrhi_host_fmt_overlay}")
    endif()

    target_include_directories(BasicRHI PRIVATE
        ${_basicrhi_reshape_common_include_dirs}
        ${_basicrhi_reshape_dx12_include_dirs}
        ${_basicrhi_reshape_vulkan_include_dirs}
    )
    set(_basicrhi_reshape_public_include_dirs ${_basicrhi_reshape_common_include_dirs})
    list(REMOVE_ITEM _basicrhi_reshape_public_include_dirs
        "${CMAKE_BINARY_DIR}/External/include"
        "${CMAKE_CURRENT_LIST_DIR}/../GPU-Reshape/ThirdParty/MD5/Include")
    set(_basicrhi_reshape_build_interface_include_dirs)
    foreach(_basicrhi_reshape_include_dir IN LISTS
        _basicrhi_reshape_public_include_dirs
        _basicrhi_reshape_dx12_include_dirs
        _basicrhi_reshape_vulkan_include_dirs)
        list(APPEND _basicrhi_reshape_build_interface_include_dirs
            "$<BUILD_INTERFACE:${_basicrhi_reshape_include_dir}>")
    endforeach()
    target_include_directories(BasicRHI INTERFACE
        ${_basicrhi_reshape_build_interface_include_dirs})

    set(_basicrhi_reshape_schema_targets)
    if(TARGET GRS.Backends.DX12.Layer)
        list(APPEND _basicrhi_reshape_schema_targets GRS.Backends.DX12.Layer)
    endif()
    if(TARGET GRS.Backends.Vulkan.Layer)
        list(APPEND _basicrhi_reshape_schema_targets GRS.Backends.Vulkan.Layer)
    endif()
    if(TARGET GRS.Features.Descriptor.Backend)
        list(APPEND _basicrhi_reshape_schema_targets GRS.Features.Descriptor.Backend)
    endif()
    if(TARGET GRS.Features.ResourceBounds.Backend)
        list(APPEND _basicrhi_reshape_schema_targets GRS.Features.ResourceBounds.Backend)
    endif()
    if(_basicrhi_reshape_schema_targets)
        add_dependencies(BasicRHI ${_basicrhi_reshape_schema_targets})
    endif()

    # ReShape is an implementation detail of BasicRHI. Keeping this PUBLIC
    # leaks ReShape's bundled External/include tree (including fmt 8) into all
    # renderer consumers, which conflicts with the application's fmt/spdlog.
    # For a static library CMake still carries the private link dependency as a
    # link-only requirement without propagating its compile usage requirements.
    target_link_libraries(BasicRHI PRIVATE
        $<LINK_ONLY:$<BUILD_INTERFACE:GRS.Libraries.Backend>>
    )
endif()

# Public header(s)
set(_basicrhi_public_headers
    "rhi.h"
    "rhi_debug.h"
    "resource_states.h"
    "rhi_feature_info.h"
    "rhi_interop.h"
    "rhi_interop_dx12.h"
    "rhi_dx12_headers.h"
    "rhi_colors.h"
    "rhi_notes.h"
    "rhi_allocator.h"
    "rhi_helpers.h"
    "rhi_shader_abi.h"
    "rhi_memcheck.h"
    "rhi_memory_tap.h"
    "rhi_pipeline_cache_files.h"
    "rhi_c.h")
if(BASICRHI_ENABLE_IMGUI)
    list(APPEND _basicrhi_public_headers "rhi_imgui_widgets.h")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/ImGuiColorTextEdit/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/BasicRHI/ImGuiColorTextEdit"
        FILES_MATCHING PATTERN "*.h")
endif()
set_target_properties(BasicRHI PROPERTIES PUBLIC_HEADER "${_basicrhi_public_headers}")

# Set sources
if(BASICRHI_ENABLE_D3D12)
    target_sources(BasicRHI PRIVATE rhi_dx12.cpp rhi_interop_dx12.cpp rhi_dx12_agility.cpp)
else()
    target_sources(BasicRHI PRIVATE rhi_dx12_stub.cpp)
endif()
if(BASICRHI_ENABLE_VULKAN)
    target_sources(BasicRHI PRIVATE rhi_vulkan.cpp rhi_vulkan_spirv_lowering.cpp)
    # The descriptor-buffer binding model lowers shaders with a SPIRV-Tools optimizer pass (rhi_vulkan_spirv_lowering.h), which
    # needs SPIRV-Tools' internal IR (source/opt): neither the Vulkan SDK nor vcpkg ships it, so SPIRV-Tools and SPIRV-Headers
    # are submodules pinned to the Vulkan SDK 1.4.357 release (SPIRV-Tools v2026.3, SPIRV-Headers at its DEPS commit).
    if(NOT TARGET SPIRV-Tools-opt)
        set(SPIRV-Headers_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/SPIRV-Headers")
        set(SPIRV_SKIP_EXECUTABLES ON CACHE BOOL "" FORCE)
        set(SPIRV_SKIP_TESTS ON CACHE BOOL "" FORCE)
        set(SPIRV_WERROR OFF CACHE BOOL "" FORCE)
        set(SPIRV_TOOLS_BUILD_STATIC ON CACHE BOOL "" FORCE)
        set(SKIP_SPIRV_TOOLS_INSTALL ON CACHE BOOL "" FORCE)
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/third_party/SPIRV-Tools" "${CMAKE_CURRENT_BINARY_DIR}/_deps/SPIRV-Tools" EXCLUDE_FROM_ALL)
        # Under Visual Studio generators SPIRV-Tools force-includes its precompiled header by name. Its util/ sources only
        # find it with source/ on the include path.
        if(TARGET SPIRV-Tools-static)
            target_include_directories(SPIRV-Tools-static PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/SPIRV-Tools/source")
        endif()
    endif()
    set(BASICRHI_SPIRV_TOOLS_INTERNAL_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/SPIRV-Tools"
        "${CMAKE_CURRENT_BINARY_DIR}/_deps/SPIRV-Tools")
    # The lowering's identity (LoweringIdentity) is a hash of its sources' content, not a file time: every checkout of the same
    # code then shares one module identifier store. Editing a source reconfigures, which updates the hash.
    set(_basicrhi_lowering_hash "")
    foreach(_basicrhi_lowering_source IN ITEMS rhi_vulkan_spirv_lowering.cpp rhi_vulkan_spirv_lowering.h)
        file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/${_basicrhi_lowering_source}" _basicrhi_source_hash)
        string(APPEND _basicrhi_lowering_hash "${_basicrhi_source_hash}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${_basicrhi_lowering_source}")
    endforeach()
    string(SHA256 _basicrhi_lowering_hash "${_basicrhi_lowering_hash}")
    string(SUBSTRING "${_basicrhi_lowering_hash}" 0 16 _basicrhi_lowering_hash)
    set_source_files_properties(rhi_vulkan_spirv_lowering.cpp PROPERTIES
        INCLUDE_DIRECTORIES "${BASICRHI_SPIRV_TOOLS_INTERNAL_INCLUDE_DIRS}"
        COMPILE_DEFINITIONS "BASICRHI_LOWERING_SOURCE_HASH=\"${_basicrhi_lowering_hash}\"")
    target_link_libraries(BasicRHI PRIVATE $<BUILD_INTERFACE:SPIRV-Tools-opt>)
    # volk owns Vulkan dispatch. Linking vulkan-1 as well can resolve volk's
    # function-pointer globals to loader import thunks in a mixed DX12/Vulkan
    # executable, making volkInitialize write through an invalid address.
    # Public because BasicRHI's Vulkan interop header includes volk.h and its
    # namespace choice must be identical in every consumer translation unit.
    target_link_libraries(BasicRHI PUBLIC $<BUILD_INTERFACE:volk::volk>)
else()
    target_sources(BasicRHI PRIVATE rhi_vulkan_stub.cpp)
endif()

# Public include paths:
# - During build (add_subdirectory consumers): this source dir
# - After install (find_package consumers): ${prefix}/include
target_include_directories(BasicRHI
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/BasicRHI>
)

# --- Installation ---

# Install the library and its public headers to standard dirs
install(TARGETS BasicRHI
    EXPORT BasicRHITargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}   # .dll on Windows
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}   # .so on Linux / .dylib on macOS
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}   # import lib / static lib if ever built as such
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/BasicRHI
)

# Export a targets file so dependents can do find_package(BasicRHI CONFIG)
install(EXPORT BasicRHITargets
    NAMESPACE BasicRHI::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/BasicRHI
)

# Optionally generate a very simple package config (so find_package(BasicRHI CONFIG) works)
include(CMakePackageConfigHelpers)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/BasicRHIConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

set(BASICRHI_PACKAGE_NEEDS_STREAMLINE ${_basicrhi_streamline_available})
set(BASICRHI_PACKAGE_NEEDS_PIX ${_basicrhi_pix_available})

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/BasicRHIConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/BasicRHIConfig.cmake"
    PATH_VARS CMAKE_INSTALL_INCLUDEDIR CMAKE_INSTALL_LIBDIR
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/BasicRHI"
)

install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/BasicRHIConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/BasicRHIConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/BasicRHI"
)

target_link_libraries(BasicRHI
PUBLIC
    $<$<OR:$<BOOL:${BASICRHI_ENABLE_TRACY_GPU_PROFILING}>,$<BOOL:${BASICRHI_ENABLE_TRACY_CPU_PROFILING}>>:Tracy::TracyClient>
PRIVATE 
    fmt::fmt
    ${BASICRHI_SPDLOG_TARGET}
)
if(BASICRHI_ENABLE_D3D12)
    target_link_libraries(BasicRHI PUBLIC Microsoft::DirectX-Headers PRIVATE d3d12 dxgi dxguid)
elseif(NOT WIN32)
    target_link_libraries(BasicRHI PUBLIC Microsoft::DirectX-Headers)
endif()

target_compile_definitions(BasicRHI PUBLIC
    BASICRHI_ENABLE_STREAMLINE=$<IF:$<BOOL:${_basicrhi_streamline_available}>,1,0>
    BASICRHI_ENABLE_PIX=$<IF:$<BOOL:${_basicrhi_pix_available}>,1,0>
    BASICRHI_ENABLE_RESHAPE=$<IF:$<BOOL:${_basicrhi_reshape_available}>,1,0>
    BASICRHI_ENABLE_TRACY_GPU_PROFILING=$<IF:$<BOOL:${BASICRHI_ENABLE_TRACY_GPU_PROFILING}>,1,0>
    BASICRHI_ENABLE_TRACY_CPU_PROFILING=$<BOOL:${BASICRHI_ENABLE_TRACY_CPU_PROFILING}>
    BASICRHI_ENABLE_D3D12=$<IF:$<BOOL:${BASICRHI_ENABLE_D3D12}>,1,0>
    BASICRHI_ENABLE_VULKAN=$<IF:$<BOOL:${BASICRHI_ENABLE_VULKAN}>,1,0>
    BASICRHI_ENABLE_MEMCHECK=$<IF:$<BOOL:${BASICRHI_ENABLE_MEMCHECK}>,1,0>
    BASICRHI_ENABLE_MEMORY_TAP=$<BOOL:${BASICRHI_ENABLE_MEMORY_TAP}>
)
target_compile_definitions(BasicRHI PUBLIC NOMINMAX)
target_compile_definitions(BasicRHI PRIVATE BASICRHI_ENABLE_PASS_CAPTURE=$<BOOL:${BASICRHI_ENABLE_PASS_CAPTURE}>)

# The D3D12 backend calls the Streamline C API when Streamline is enabled; the renderer links the interposer, but a test or
# tool executable that links BasicRHI on its own must provide the API. BasicRHI::StreamlineStubs plays the host (no
# interposer, a pass-through by default). Link it through basicrhi_link_test_host so a new executable cannot forget it.
if(_basicrhi_streamline_available AND WIN32 AND NOT TARGET BasicRHIStreamlineStubs)
    add_library(BasicRHIStreamlineStubs STATIC tests/StreamlineStubs.cpp)
    target_include_directories(BasicRHIStreamlineStubs PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    target_compile_features(BasicRHIStreamlineStubs PRIVATE cxx_std_20)
    if(TARGET Streamline::headers)
        target_link_libraries(BasicRHIStreamlineStubs PUBLIC Streamline::headers)
    else()
        target_include_directories(BasicRHIStreamlineStubs PUBLIC "${_basicrhi_streamline_manual_include}")
    endif()
    target_link_libraries(BasicRHIStreamlineStubs PRIVATE dxgi)
    add_library(BasicRHI::StreamlineStubs ALIAS BasicRHIStreamlineStubs)
endif()
function(basicrhi_link_test_host a_target)
    if(TARGET BasicRHIStreamlineStubs)
        target_link_libraries(${a_target} PRIVATE BasicRHI::StreamlineStubs)
    endif()
endfunction()

if(BASICRHI_BUILD_TESTS)
    # Registers the smokes with ctest when BasicRHI is the top-level project. A parent project calls enable_testing()
    # itself, so nothing changes for one that includes BasicRHI.
    if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
        enable_testing()
    endif()
    if(BASICRHI_ENABLE_VULKAN)
        add_executable(BasicRHIVulkanSmoke tests/VulkanSmoke.cpp)
        set_target_properties(BasicRHIVulkanSmoke PROPERTIES OUTPUT_NAME "BasicRHIVulkanSmoke_v2")
        target_link_libraries(BasicRHIVulkanSmoke PRIVATE BasicRHI::BasicRHI)
        basicrhi_link_test_host(BasicRHIVulkanSmoke)
        add_executable(BasicRHIVulkanAdoptionSmoke tests/VulkanAdoptionSmoke.cpp)
        target_link_libraries(BasicRHIVulkanAdoptionSmoke PRIVATE BasicRHI::BasicRHI)
        if(_basicrhi_streamline_available AND WIN32)
            # BasicRHI references the Streamline C API; the smoke test does not load the interposer.
            target_sources(BasicRHIVulkanAdoptionSmoke PRIVATE tests/StreamlineStubs.cpp)
            if(TARGET Streamline::headers)
                target_link_libraries(BasicRHIVulkanAdoptionSmoke PRIVATE Streamline::headers)
            else()
                target_include_directories(BasicRHIVulkanAdoptionSmoke PRIVATE "${_basicrhi_streamline_manual_include}")
            endif()
        endif()
        add_test(NAME BasicRHIVulkanAdoptionSmoke COMMAND BasicRHIVulkanAdoptionSmoke)
        add_test(NAME BasicRHIVulkanAdoptionSmoke.HostSubmit COMMAND BasicRHIVulkanAdoptionSmoke submit)
        # Every binding model on one GPU (BASICRHI_VK_BINDING forces the model of a device BasicRHI creates).
        add_test(NAME BasicRHIVulkanSmoke.DescriptorHeap COMMAND BasicRHIVulkanSmoke)
        set_tests_properties(BasicRHIVulkanSmoke.DescriptorHeap PROPERTIES ENVIRONMENT "BASICRHI_VK_BINDING=heap")
        add_test(NAME BasicRHIVulkanSmoke.DescriptorBuffer COMMAND BasicRHIVulkanSmoke)
        set_tests_properties(BasicRHIVulkanSmoke.DescriptorBuffer PROPERTIES ENVIRONMENT "BASICRHI_VK_BINDING=buffer")
        add_test(NAME BasicRHIVulkanSmoke.DescriptorSets COMMAND BasicRHIVulkanSmoke)
        set_tests_properties(BasicRHIVulkanSmoke.DescriptorSets PROPERTIES ENVIRONMENT "BASICRHI_VK_BINDING=sets")
        # A device without a transfer-only family: the copy queue kept for an uploader is a compute queue.
        add_test(NAME BasicRHIVulkanSmoke.KeptComputeQueue COMMAND BasicRHIVulkanSmoke)
        set_tests_properties(BasicRHIVulkanSmoke.KeptComputeQueue PROPERTIES ENVIRONMENT "BASICRHI_VK_SPARE_COPY_QUEUE=compute")
        # And with one compute queue, which the uploader takes: the compute kind is then on the graphics queue.
        add_test(NAME BasicRHIVulkanSmoke.KeptOnlyComputeQueue COMMAND BasicRHIVulkanSmoke)
        set_tests_properties(BasicRHIVulkanSmoke.KeptOnlyComputeQueue PROPERTIES ENVIRONMENT "BASICRHI_VK_SPARE_COPY_QUEUE=compute1")

        # The descriptor-buffer lowering on HLSL fixtures (tests/lowering: compiled with the shader ABI's DXC flags, lowered,
        # validated). No GPU needed.
        include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/BasicRHIShaderFlags.cmake")
        add_executable(BasicRHISpirvLoweringTests tests/SpirvLoweringTests.cpp)
        target_link_libraries(BasicRHISpirvLoweringTests PRIVATE BasicRHI::BasicRHI SPIRV-Tools-opt)
        target_include_directories(BasicRHISpirvLoweringTests PRIVATE ${BASICRHI_SPIRV_TOOLS_INTERNAL_INCLUDE_DIRS})
        add_subdirectory(tests/lowering)
        add_test(NAME BasicRHISpirvLoweringTests COMMAND BasicRHISpirvLoweringTests)

        # Stencil, blend factor, dynamic viewport/scissor and depth clip draws (the twin of BasicRHID3D12FixedFunctionSmoke).
        set(_basicrhi_ff_spirv "${CMAKE_CURRENT_BINARY_DIR}/fixed_function_spirv")
        set(_basicrhi_ff_source "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixed_function/FixedFunctionSmoke.hlsl")
        basicrhi_compile_spirv(OUTPUT "${_basicrhi_ff_spirv}/VSMain.spv" SOURCE "${_basicrhi_ff_source}" ENTRY VSMain PROFILE vs_6_6)
        basicrhi_compile_spirv(OUTPUT "${_basicrhi_ff_spirv}/VSFar.spv" SOURCE "${_basicrhi_ff_source}" ENTRY VSFar PROFILE vs_6_6)
        basicrhi_compile_spirv(OUTPUT "${_basicrhi_ff_spirv}/PSMain.spv" SOURCE "${_basicrhi_ff_source}" ENTRY PSMain PROFILE ps_6_6)
        add_executable(BasicRHIVulkanFixedFunctionSmoke tests/VulkanFixedFunctionSmoke.cpp
            "${_basicrhi_ff_spirv}/VSMain.spv" "${_basicrhi_ff_spirv}/VSFar.spv" "${_basicrhi_ff_spirv}/PSMain.spv")
        target_link_libraries(BasicRHIVulkanFixedFunctionSmoke PRIVATE BasicRHI::BasicRHI)
        target_compile_definitions(BasicRHIVulkanFixedFunctionSmoke PRIVATE BASICRHI_FIXED_FUNCTION_SPIRV_DIR="${_basicrhi_ff_spirv}")
        add_test(NAME BasicRHIVulkanFixedFunctionSmoke COMMAND BasicRHIVulkanFixedFunctionSmoke)
        set_tests_properties(BasicRHIVulkanFixedFunctionSmoke PROPERTIES SKIP_RETURN_CODE 77)

        # The packed 16-bit and shared-exponent formats, as a shader reads them.
        set(_basicrhi_pf_spirv "${CMAKE_CURRENT_BINARY_DIR}/packed_format_spirv")
        set(_basicrhi_pf_source "${CMAKE_CURRENT_SOURCE_DIR}/tests/packed_formats/PackedFormatSmoke.hlsl")
        basicrhi_compile_spirv(OUTPUT "${_basicrhi_pf_spirv}/VSMain.spv" SOURCE "${_basicrhi_pf_source}" ENTRY VSMain PROFILE vs_6_6)
        basicrhi_compile_spirv(OUTPUT "${_basicrhi_pf_spirv}/PSMain.spv" SOURCE "${_basicrhi_pf_source}" ENTRY PSMain PROFILE ps_6_6)
        add_executable(BasicRHIPackedFormatSmoke tests/PackedFormatSmoke.cpp "${_basicrhi_pf_spirv}/VSMain.spv" "${_basicrhi_pf_spirv}/PSMain.spv")
        target_link_libraries(BasicRHIPackedFormatSmoke PRIVATE BasicRHI::BasicRHI)
        basicrhi_link_test_host(BasicRHIPackedFormatSmoke)
        target_compile_definitions(BasicRHIPackedFormatSmoke PRIVATE BASICRHI_PACKED_FORMAT_SPIRV_DIR="${_basicrhi_pf_spirv}")
        add_test(NAME BasicRHIPackedFormatSmoke COMMAND BasicRHIPackedFormatSmoke)
    endif()
    if(BASICRHI_ENABLE_D3D12 AND WIN32)
        add_executable(BasicRHID3D12AliasingSmoke tests/D3D12AliasingSmoke.cpp)
        target_link_libraries(BasicRHID3D12AliasingSmoke PRIVATE BasicRHI::BasicRHI)
        # Small placed buffers as ranges of a buffer over their heap: placement, addresses, maps, copies and views.
        add_executable(BasicRHID3D12PackedBufferSmoke tests/D3D12PackedBufferSmoke.cpp)
        target_link_libraries(BasicRHID3D12PackedBufferSmoke PRIVATE BasicRHI::BasicRHI)
        basicrhi_link_test_host(BasicRHID3D12PackedBufferSmoke)
        add_test(NAME BasicRHID3D12PackedBufferSmoke COMMAND BasicRHID3D12PackedBufferSmoke)
        # Stencil, blend factor and dynamic viewport/scissor draws; the shaders are compiled at run time (d3dcompiler).
        add_executable(BasicRHID3D12FixedFunctionSmoke tests/D3D12FixedFunctionSmoke.cpp)
        target_link_libraries(BasicRHID3D12FixedFunctionSmoke PRIVATE BasicRHI::BasicRHI d3dcompiler)
        basicrhi_link_test_host(BasicRHID3D12FixedFunctionSmoke)
        add_test(NAME BasicRHID3D12FixedFunctionSmoke COMMAND BasicRHID3D12FixedFunctionSmoke)
        # Constant buffers bound through root descriptor tables based at a pushed heap slot (LayoutRangeSource::PushIndex).
        add_executable(BasicRHID3D12PushIndexSmoke tests/D3D12PushIndexSmoke.cpp)
        target_link_libraries(BasicRHID3D12PushIndexSmoke PRIVATE BasicRHI::BasicRHI d3dcompiler)
        basicrhi_link_test_host(BasicRHID3D12PushIndexSmoke)
        add_test(NAME BasicRHID3D12PushIndexSmoke COMMAND BasicRHID3D12PushIndexSmoke)

        if(BASICRHI_ENABLE_PASS_CAPTURE)
            # Dumps two passes of a kept list; the dumps stay in the build folder for the replayer. DXC is the Windows SDK's.
            add_executable(BasicRHID3D12PassCaptureSmoke tests/D3D12PassCaptureSmoke.cpp)
            target_link_libraries(BasicRHID3D12PassCaptureSmoke PRIVATE BasicRHI::BasicRHI)
            basicrhi_link_test_host(BasicRHID3D12PassCaptureSmoke)
            add_test(NAME BasicRHID3D12PassCaptureSmoke COMMAND BasicRHID3D12PassCaptureSmoke "${CMAKE_CURRENT_BINARY_DIR}/pass_capture"
                "$ENV{WindowsSdkDir}bin/$ENV{WindowsSDKVersion}x64")
        endif()

        # Clustered raytracing needs the preview runtime and SM 6.10 compiler the renderer ships beside BasicRHI.
        set(_basicrhi_rt_tools "${CMAKE_CURRENT_SOURCE_DIR}/../BasicRenderer")
        if(EXISTS "${_basicrhi_rt_tools}/dxc.exe" AND EXISTS "${_basicrhi_rt_tools}/D3D/D3D12Core.dll")
            set(_basicrhi_rt_generated "${CMAKE_CURRENT_BINARY_DIR}/rt_smoke_shaders")
            file(MAKE_DIRECTORY "${_basicrhi_rt_generated}")
            set(_basicrhi_rt_source "${CMAKE_CURRENT_SOURCE_DIR}/tests/D3D12RaytracingSmoke.hlsl")
            add_custom_command(
                OUTPUT "${_basicrhi_rt_generated}/D3D12RaytracingSmoke_cs.h"
                COMMAND "${_basicrhi_rt_tools}/dxc.exe" -nologo -T cs_6_10 -E CSMain -D RAY_QUERY_PATH=1 -Vn g_rayQueryCS
                    -Fh "${_basicrhi_rt_generated}/D3D12RaytracingSmoke_cs.h" "${_basicrhi_rt_source}"
                DEPENDS "${_basicrhi_rt_source}" VERBATIM)
            add_custom_command(
                OUTPUT "${_basicrhi_rt_generated}/D3D12RaytracingSmoke_omm_cs.h"
                COMMAND "${_basicrhi_rt_tools}/dxc.exe" -nologo -T cs_6_10 -E CSOmm -D RAY_QUERY_PATH=1 -Vn g_ommQueryCS
                    -Fh "${_basicrhi_rt_generated}/D3D12RaytracingSmoke_omm_cs.h" "${_basicrhi_rt_source}"
                DEPENDS "${_basicrhi_rt_source}" VERBATIM)
            add_custom_command(
                OUTPUT "${_basicrhi_rt_generated}/D3D12RaytracingSmoke_lib.h"
                COMMAND "${_basicrhi_rt_tools}/dxc.exe" -nologo -T lib_6_10 -Vn g_traceLibrary
                    -Fh "${_basicrhi_rt_generated}/D3D12RaytracingSmoke_lib.h" "${_basicrhi_rt_source}"
                DEPENDS "${_basicrhi_rt_source}" VERBATIM)
            add_executable(BasicRHID3D12RaytracingSmoke tests/D3D12RaytracingSmoke.cpp
                "${_basicrhi_rt_generated}/D3D12RaytracingSmoke_cs.h" "${_basicrhi_rt_generated}/D3D12RaytracingSmoke_omm_cs.h"
                "${_basicrhi_rt_generated}/D3D12RaytracingSmoke_lib.h")
            target_include_directories(BasicRHID3D12RaytracingSmoke PRIVATE "${_basicrhi_rt_generated}")
            target_link_libraries(BasicRHID3D12RaytracingSmoke PRIVATE BasicRHI::BasicRHI)
            if(_basicrhi_streamline_available)
                # BasicRHI references the Streamline C API; the test doesn't load the interposer.
                target_sources(BasicRHID3D12RaytracingSmoke PRIVATE tests/StreamlineStubs.cpp)
                if(TARGET Streamline::headers)
                    target_link_libraries(BasicRHID3D12RaytracingSmoke PRIVATE Streamline::headers)
                else()
                    target_include_directories(BasicRHID3D12RaytracingSmoke PRIVATE "${_basicrhi_streamline_manual_include}")
                endif()
            endif()
            add_custom_command(TARGET BasicRHID3D12RaytracingSmoke POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_directory "${_basicrhi_rt_tools}/D3D" "$<TARGET_FILE_DIR:BasicRHID3D12RaytracingSmoke>/D3D" VERBATIM)
            add_test(NAME BasicRHID3D12RaytracingSmoke COMMAND BasicRHID3D12RaytracingSmoke)
            set_tests_properties(BasicRHID3D12RaytracingSmoke PROPERTIES SKIP_RETURN_CODE 77)

            # Reserved buffers (Queue::UpdateBufferTiles): tiles without memory, clusters and DirectStorage in reserved memory. Run by
            # hand with `timing` it measures what mapping costs; ctest runs the checks only, with the debug layer.
            set(_basicrhi_reserved_source "${CMAKE_CURRENT_SOURCE_DIR}/tests/D3D12ReservedBufferSmoke.hlsl")
            set(_basicrhi_reserved_headers)
            foreach(_entry CSFill CSReadRandom CSReadBlocks CSReadLinear CSTrace)
                # The debug layer warns about every shader of the preview model, so only the one that needs it uses it.
                set(_model cs_6_6)
                if(_entry STREQUAL "CSTrace")
                    set(_model cs_6_10)
                endif()
                add_custom_command(
                    OUTPUT "${_basicrhi_rt_generated}/D3D12ReservedBufferSmoke_${_entry}.h"
                    COMMAND "${_basicrhi_rt_tools}/dxc.exe" -nologo -T ${_model} -E ${_entry} -Vn g_${_entry}
                        -Fh "${_basicrhi_rt_generated}/D3D12ReservedBufferSmoke_${_entry}.h" "${_basicrhi_reserved_source}"
                    DEPENDS "${_basicrhi_reserved_source}" VERBATIM)
                list(APPEND _basicrhi_reserved_headers "${_basicrhi_rt_generated}/D3D12ReservedBufferSmoke_${_entry}.h")
            endforeach()
            add_executable(BasicRHID3D12ReservedBufferSmoke tests/D3D12ReservedBufferSmoke.cpp ${_basicrhi_reserved_headers})
            target_include_directories(BasicRHID3D12ReservedBufferSmoke PRIVATE "${_basicrhi_rt_generated}")
            target_link_libraries(BasicRHID3D12ReservedBufferSmoke PRIVATE BasicRHI::BasicRHI)
            basicrhi_link_test_host(BasicRHID3D12ReservedBufferSmoke)
            # The renderer's DirectStorage, loaded at run time; without it that case is skipped.
            set(_basicrhi_dstorage "${_basicrhi_rt_tools}/ThirdParty/DirectStorage/bin/x64")
            if(EXISTS "${_basicrhi_rt_tools}/include/ThirdParty/DirectStorage/dstorage.h" AND EXISTS "${_basicrhi_dstorage}/dstorage.dll")
                target_include_directories(BasicRHID3D12ReservedBufferSmoke PRIVATE "${_basicrhi_rt_tools}/include/ThirdParty/DirectStorage")
                target_compile_definitions(BasicRHID3D12ReservedBufferSmoke PRIVATE BASICRHI_TEST_DIRECTSTORAGE="${_basicrhi_dstorage}")
            endif()
            add_custom_command(TARGET BasicRHID3D12ReservedBufferSmoke POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_directory "${_basicrhi_rt_tools}/D3D" "$<TARGET_FILE_DIR:BasicRHID3D12ReservedBufferSmoke>/D3D" VERBATIM)
            add_test(NAME BasicRHID3D12ReservedBufferSmoke COMMAND BasicRHID3D12ReservedBufferSmoke)
            set_tests_properties(BasicRHID3D12ReservedBufferSmoke PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
        endif()
    endif()
    if(WIN32 AND (BASICRHI_ENABLE_D3D12 OR BASICRHI_ENABLE_VULKAN))
        # A window, a swapchain and a few hundred presents per backend: vsync, HDR colour spaces, frame latency.
        add_executable(BasicRHIPresentSmoke tests/PresentSmoke.cpp)
        target_link_libraries(BasicRHIPresentSmoke PRIVATE BasicRHI::BasicRHI)
        basicrhi_link_test_host(BasicRHIPresentSmoke)
        add_test(NAME BasicRHIPresentSmoke COMMAND BasicRHIPresentSmoke)
        set_tests_properties(BasicRHIPresentSmoke PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    if(BASICRHI_ENABLE_D3D12 AND BASICRHI_ENABLE_VULKAN AND WIN32 AND _basicrhi_streamline_available)
        # Swapchains a presentation layer may wrap: create, rebuild and replace order, and where the images come from. The
        # executable plays the host's Streamline (its exports on Vulkan, StreamlineStubs' pass-through on D3D12).
        add_executable(BasicRHIPresentationLayerSmoke tests/PresentationLayerSmoke.cpp tests/StreamlineStubs.cpp)
        target_link_libraries(BasicRHIPresentationLayerSmoke PRIVATE BasicRHI::BasicRHI)
        if(TARGET Streamline::headers)
            target_link_libraries(BasicRHIPresentationLayerSmoke PRIVATE Streamline::headers)
        else()
            target_include_directories(BasicRHIPresentationLayerSmoke PRIVATE "${_basicrhi_streamline_manual_include}")
        endif()
        add_test(NAME BasicRHIPresentationLayerSmoke COMMAND BasicRHIPresentationLayerSmoke)
        set_tests_properties(BasicRHIPresentationLayerSmoke PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    if(BASICRHI_ENABLE_D3D12 AND BASICRHI_ENABLE_VULKAN AND WIN32)
        add_executable(BasicRHIWin32InteropSmoke tests/Win32InteropSmoke.cpp tests/StreamlineStubs.cpp)
        target_link_libraries(BasicRHIWin32InteropSmoke PRIVATE BasicRHI::BasicRHI)
        if(TARGET Streamline::headers)
            target_link_libraries(BasicRHIWin32InteropSmoke PRIVATE Streamline::headers)
        endif()
        add_test(NAME BasicRHIWin32InteropSmoke COMMAND BasicRHIWin32InteropSmoke)
        add_executable(BasicRHIWin32SharedHeapAliasSmoke tests/Win32SharedHeapAliasSmoke.cpp tests/StreamlineStubs.cpp)
        target_link_libraries(BasicRHIWin32SharedHeapAliasSmoke PRIVATE BasicRHI::BasicRHI)
        if(TARGET Streamline::headers)
            target_link_libraries(BasicRHIWin32SharedHeapAliasSmoke PRIVATE Streamline::headers)
        endif()
        add_test(NAME BasicRHIWin32SharedHeapAliasSmoke COMMAND BasicRHIWin32SharedHeapAliasSmoke)
        set_tests_properties(BasicRHIWin32SharedHeapAliasSmoke PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    # Which pipeline cache files are kept and removed, on a temporary folder. No GPU needed.
    add_executable(BasicRHIPipelineCacheFilesTests tests/PipelineCacheFilesTests.cpp)
    target_link_libraries(BasicRHIPipelineCacheFilesTests PRIVATE BasicRHI::BasicRHI)
    basicrhi_link_test_host(BasicRHIPipelineCacheFilesTests)
    add_test(NAME BasicRHIPipelineCacheFilesTests COMMAND BasicRHIPipelineCacheFilesTests)
    if(WIN32 AND (BASICRHI_ENABLE_VULKAN OR BASICRHI_ENABLE_D3D12))
        # The on-disk pipeline cache, and the allocator's owner labels and spillable placement; the backend is the argument.
        set(_basicrhi_pc_source "${CMAKE_CURRENT_SOURCE_DIR}/tests/pipeline_cache/PipelineCacheSmoke.hlsl")
        add_executable(BasicRHIPipelineCacheSmoke tests/PipelineCacheSmoke.cpp)
        target_link_libraries(BasicRHIPipelineCacheSmoke PRIVATE BasicRHI::BasicRHI)
        basicrhi_link_test_host(BasicRHIPipelineCacheSmoke)
        target_compile_definitions(BasicRHIPipelineCacheSmoke PRIVATE BASICRHI_PIPELINE_CACHE_HLSL="${_basicrhi_pc_source}")
        add_executable(BasicRHIAllocatorPlacementSmoke tests/AllocatorPlacementSmoke.cpp)
        target_link_libraries(BasicRHIAllocatorPlacementSmoke PRIVATE BasicRHI::BasicRHI)
        basicrhi_link_test_host(BasicRHIAllocatorPlacementSmoke)
        # Defragmentation with CopyRetain: moved contents, owner records, and blocks freed only after the old ranges go.
        add_executable(BasicRHIAllocatorDefragmentSmoke tests/AllocatorDefragmentSmoke.cpp)
        target_link_libraries(BasicRHIAllocatorDefragmentSmoke PRIVATE BasicRHI::BasicRHI)
        basicrhi_link_test_host(BasicRHIAllocatorDefragmentSmoke)
        if(BASICRHI_ENABLE_VULKAN)
            set(_basicrhi_pc_spirv "${CMAKE_CURRENT_BINARY_DIR}/pipeline_cache_spirv")
            set(_basicrhi_pc_outputs)
            foreach(_threads 1 2 4 8)
                basicrhi_compile_spirv(OUTPUT "${_basicrhi_pc_spirv}/CSMain${_threads}.spv" SOURCE "${_basicrhi_pc_source}"
                    ENTRY CSMain PROFILE cs_6_6 DEFINES THREADS=${_threads})
                list(APPEND _basicrhi_pc_outputs "${_basicrhi_pc_spirv}/CSMain${_threads}.spv")
            endforeach()
            basicrhi_compile_spirv(OUTPUT "${_basicrhi_pc_spirv}/VSMain.spv" SOURCE "${_basicrhi_pc_source}" ENTRY VSMain PROFILE vs_6_6)
            basicrhi_compile_spirv(OUTPUT "${_basicrhi_pc_spirv}/PSMain.spv" SOURCE "${_basicrhi_pc_source}" ENTRY PSMain PROFILE ps_6_6)
            list(APPEND _basicrhi_pc_outputs "${_basicrhi_pc_spirv}/VSMain.spv" "${_basicrhi_pc_spirv}/PSMain.spv")
            target_sources(BasicRHIPipelineCacheSmoke PRIVATE ${_basicrhi_pc_outputs})
            target_compile_definitions(BasicRHIPipelineCacheSmoke PRIVATE BASICRHI_PIPELINE_CACHE_SPIRV_DIR="${_basicrhi_pc_spirv}")
            add_test(NAME BasicRHIPipelineCacheSmoke.Vulkan COMMAND BasicRHIPipelineCacheSmoke vulkan)
            add_test(NAME BasicRHIAllocatorPlacementSmoke.Vulkan COMMAND BasicRHIAllocatorPlacementSmoke vulkan)
            add_test(NAME BasicRHIAllocatorDefragmentSmoke.Vulkan COMMAND BasicRHIAllocatorDefragmentSmoke vulkan)
            if(BASICRHI_ENABLE_MEMORY_TAP)
                # The memory tap: spaces, placements, a kept list's recording at each submission, a list reset while the tap
                # holds its recording, and frees.
                set(_basicrhi_mt_spirv "${CMAKE_CURRENT_BINARY_DIR}/memory_tap_spirv")
                basicrhi_compile_spirv(OUTPUT "${_basicrhi_mt_spirv}/CSMain.spv" SOURCE "${_basicrhi_pc_source}"
                    ENTRY CSMain PROFILE cs_6_6 DEFINES THREADS=1)
                add_executable(BasicRHIMemoryTapSmoke tests/MemoryTapSmoke.cpp "${_basicrhi_mt_spirv}/CSMain.spv")
                target_link_libraries(BasicRHIMemoryTapSmoke PRIVATE BasicRHI::BasicRHI)
                basicrhi_link_test_host(BasicRHIMemoryTapSmoke)
                target_compile_definitions(BasicRHIMemoryTapSmoke PRIVATE BASICRHI_MEMORY_TAP_SPIRV_DIR="${_basicrhi_mt_spirv}")
                add_test(NAME BasicRHIMemoryTapSmoke.Vulkan COMMAND BasicRHIMemoryTapSmoke vulkan)
            endif()
        endif()
        if(BASICRHI_ENABLE_D3D12)
            # The D3D12 shaders are compiled at run time (d3dcompiler).
            target_link_libraries(BasicRHIPipelineCacheSmoke PRIVATE d3dcompiler)
            add_test(NAME BasicRHIPipelineCacheSmoke.D3D12 COMMAND BasicRHIPipelineCacheSmoke d3d12)
            add_test(NAME BasicRHIAllocatorPlacementSmoke.D3D12 COMMAND BasicRHIAllocatorPlacementSmoke d3d12)
            add_test(NAME BasicRHIAllocatorDefragmentSmoke.D3D12 COMMAND BasicRHIAllocatorDefragmentSmoke d3d12)
            if(TARGET BasicRHIMemoryTapSmoke)
                target_link_libraries(BasicRHIMemoryTapSmoke PRIVATE d3dcompiler)
                add_test(NAME BasicRHIMemoryTapSmoke.D3D12 COMMAND BasicRHIMemoryTapSmoke d3d12)
            endif()
        endif()
    endif()
endif()
