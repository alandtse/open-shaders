# NRD embeds DXBC in a Windows-target static library, but ShaderMake is a
# build-host executable. Keep the pinned upstream sources and avoid Windows
# registry discovery on the Linux-ClangCL host.
include(FetchContent)
include(ExternalProject)

find_program(_nrd_host_cc NAMES gcc cc REQUIRED NO_CMAKE_FIND_ROOT_PATH)
find_program(_nrd_host_cxx NAMES g++ c++ REQUIRED NO_CMAKE_FIND_ROOT_PATH)
find_program(_nrd_wine NAMES wine REQUIRED NO_CMAKE_FIND_ROOT_PATH)

# Match the ShaderMake revision selected by extern/NRD/CMakeLists.txt.
FetchContent_Declare(
    nrd_shadermake
    URL
        https://github.com/NVIDIA-RTX/ShaderMake/archive/18f5a344e7ca8fa65daaf079d07bc8ce38453e05.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR _no_cmake_subdirectory
)
FetchContent_MakeAvailable(nrd_shadermake)

# ShaderMakeBlob is linked into NRD and must use the Windows target ABI.
add_library(
    ShaderMakeBlob
    STATIC
    "${nrd_shadermake_SOURCE_DIR}/ShaderMake/ShaderBlob.cpp"
    "${nrd_shadermake_SOURCE_DIR}/ShaderMake/ShaderBlob.h"
)
target_include_directories(ShaderMakeBlob PUBLIC "${nrd_shadermake_SOURCE_DIR}")
target_compile_features(ShaderMakeBlob PRIVATE cxx_std_17)

# Build the generator with a separate native compiler and build directory.
# NRD sees the ShaderMake target and skips its own compiler discovery.
set(_nrd_host_build "${CMAKE_CURRENT_BINARY_DIR}/nrd-host-shadermake")
set(SHADERMAKE_PATH "${_nrd_host_build}/ShaderMake")
ExternalProject_Add(
    ShaderMake
    SOURCE_DIR "${nrd_shadermake_SOURCE_DIR}/ShaderMake"
    BINARY_DIR "${_nrd_host_build}"
    CMAKE_GENERATOR Ninja
    CMAKE_ARGS
        "-DCMAKE_BUILD_TYPE=Release" "-DCMAKE_C_COMPILER=${_nrd_host_cc}"
        "-DCMAKE_CXX_COMPILER=${_nrd_host_cxx}" "-DCMAKE_TOOLCHAIN_FILE="
    BUILD_BYPRODUCTS "${SHADERMAKE_PATH}"
    INSTALL_COMMAND ""
)

# ShaderMake needs full FXC semantics (-Fo binary output, -I, NAME=VALUE
# macros and optimization flags), not the header-only fxc2 used by DirectXTK.
# Use a versioned Microsoft SDK package solely as a build-host dependency.
# A caller may instead point NRD_HOST_FXC at an existing x64 SDK fxc.exe.
set(NRD_HOST_FXC "" CACHE FILEPATH "Windows SDK x64 fxc.exe for NRD under Wine")
if(NOT NRD_HOST_FXC)
    set(_nrd_sdk_version "10.0.28000.2705")
    FetchContent_Declare(
        nrd_windows_sdk
        URL
            "https://api.nuget.org/v3-flatcontainer/microsoft.windows.sdk.cpp/${_nrd_sdk_version}/microsoft.windows.sdk.cpp.${_nrd_sdk_version}.nupkg"
        DOWNLOAD_NAME windows-sdk.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        SOURCE_SUBDIR _no_cmake_subdirectory
    )
    FetchContent_MakeAvailable(nrd_windows_sdk)
    file(GLOB_RECURSE _nrd_sdk_files "${nrd_windows_sdk_SOURCE_DIR}/*")
    list(
        FILTER _nrd_sdk_files
        INCLUDE
        REGEX "/[xX]64/[fF][xX][cC]\\.[eE][xX][eE]$"
    )
    list(LENGTH _nrd_sdk_files _nrd_fxc_count)
    if(NOT _nrd_fxc_count EQUAL 1)
        message(
            FATAL_ERROR
            "NRD: expected one x64 FXC in Windows SDK package; found ${_nrd_fxc_count}. Set NRD_HOST_FXC explicitly."
        )
    endif()
    list(GET _nrd_sdk_files 0 NRD_HOST_FXC)
endif()
if(NOT EXISTS "${NRD_HOST_FXC}")
    message(FATAL_ERROR "NRD: FXC not found at ${NRD_HOST_FXC}")
endif()
get_filename_component(_nrd_fxc_dir "${NRD_HOST_FXC}" DIRECTORY)
file(
    GLOB _nrd_dll
    "${_nrd_fxc_dir}/[dD]3[dD][cC][oO][mM][pP][iI][lL][eE][rR]_47.[dD][lL][lL]"
)
if(NOT _nrd_dll AND DEFINED nrd_windows_sdk_SOURCE_DIR)
    file(
        GLOB _nrd_dll
        "${nrd_windows_sdk_SOURCE_DIR}/c/Redist/D3D/x64/[dD]3[dD][cC][oO][mM][pP][iI][lL][eE][rR]_47.[dD][lL][lL]"
    )
endif()
if(NOT _nrd_dll)
    message(
        FATAL_ERROR
        "NRD: put the Microsoft d3dcompiler_47.dll alongside ${NRD_HOST_FXC}"
    )
endif()
list(GET _nrd_dll 0 _nrd_dll_path)
# Stage the compiler pair together without changing the SDK extraction.
set(_nrd_fxc_stage "${CMAKE_CURRENT_BINARY_DIR}/nrd-fxc-sdk")
file(MAKE_DIRECTORY "${_nrd_fxc_stage}")
file(COPY_FILE "${NRD_HOST_FXC}" "${_nrd_fxc_stage}/fxc.exe" ONLY_IF_DIFFERENT)
file(
    COPY_FILE "${_nrd_dll_path}"
    "${_nrd_fxc_stage}/d3dcompiler_47.dll"
    ONLY_IF_DIFFERENT
)

# ShaderMake's native process invokes the compiler via a shell. Convert
# absolute POSIX paths to Wine's Z: drive; flags are dash-prefixed.
set(SHADERMAKE_FXC_PATH "${CMAKE_CURRENT_BINARY_DIR}/nrd-fxc")
file(
    CONFIGURE
    OUTPUT "${SHADERMAKE_FXC_PATH}"
    CONTENT
        [=[#!/usr/bin/env bash
set -euo pipefail
args=()
for arg in "$@"; do
    if [[ "$arg" == /* ]]; then
        arg="Z:${arg//\//\\}"
    fi
    args+=("$arg")
done
export WINEDEBUG=-all
export WINEDLLOVERRIDES="d3dcompiler_47=n"
exec "@_nrd_wine@" "@_nrd_fxc_stage@/fxc.exe" "${args[@]}"
]=]
    @ONLY
)
file(
    CHMOD "${SHADERMAKE_FXC_PATH}"
    PERMISSIONS
        OWNER_READ
        OWNER_WRITE
        OWNER_EXECUTE
        GROUP_READ
        GROUP_EXECUTE
        WORLD_READ
        WORLD_EXECUTE
)

# Avoid sharing generated shader bytecode across independent build trees.
set(NRD_SHADERS_PATH
    "${CMAKE_CURRENT_BINARY_DIR}/nrd-shaders"
    CACHE STRING
    ""
    FORCE
)
message(
    STATUS
    "NRD: native ShaderMake and Wine FXC configured for cross-compilation"
)
