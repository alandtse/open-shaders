# Reject AIO archives missing essential native DX12 binaries or runtime payloads.
if(NOT DEFINED AIO_STAGE_DIR OR NOT IS_DIRECTORY "${AIO_STAGE_DIR}")
    message(FATAL_ERROR "AIO verification requires an existing AIO_STAGE_DIR")
endif()
set(_required
    "SKSE/Plugins/CommunityShaders.dll"
    "Shaders/Features/DX12.ini"
)
include("${CMAKE_CURRENT_LIST_DIR}/NativeDXILManifest.cmake")
foreach(_native_path IN LISTS NATIVE_DXIL_RELATIVE_PATHS)
    list(APPEND _required "Shaders/${_native_path}")
endforeach()
foreach(_path IN LISTS _required)
    set(_full "${AIO_STAGE_DIR}/${_path}")
    if(NOT EXISTS "${_full}" OR IS_DIRECTORY "${_full}")
        message(FATAL_ERROR "AIO payload missing: ${_path}")
    endif()
    file(SIZE "${_full}" _size)
    if(_size EQUAL 0)
        message(FATAL_ERROR "AIO payload is empty: ${_path}")
    endif()
endforeach()
list(LENGTH _required _count)
message(
    STATUS
    "Verified ${_count} required AIO payload files (including native DXIL)"
)
