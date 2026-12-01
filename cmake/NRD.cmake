# The guide shader's packing must match the SDK encodings.
set(NRD_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
set(NRD_NRI OFF CACHE BOOL "" FORCE)
set(NRD_EMBEDS_SPIRV_SHADERS OFF CACHE BOOL "" FORCE)
set(NRD_EMBEDS_DXIL_SHADERS OFF CACHE BOOL "" FORCE)
set(NRD_EMBEDS_DXBC_SHADERS ON CACHE BOOL "" FORCE)
set(NRD_NORMAL_ENCODING "2" CACHE STRING "" FORCE)
set(NRD_ROUGHNESS_ENCODING "1" CACHE STRING "" FORCE)
set(REBLUR_PERFORMANCE_MODE ON CACHE BOOL "" FORCE)
if(CMAKE_CROSSCOMPILING AND NOT CMAKE_HOST_WIN32)
    include(${CMAKE_SOURCE_DIR}/cmake/NRD-CrossCompile.cmake)
endif()
add_subdirectory(${CMAKE_SOURCE_DIR}/extern/NRD EXCLUDE_FROM_ALL)
# The static library needs no DLL version resource (upstream filename case differs).
if(CMAKE_CROSSCOMPILING AND NOT CMAKE_HOST_WIN32 AND NRD_STATIC_LIBRARY)
    set_source_files_properties(
        "${CMAKE_SOURCE_DIR}/extern/NRD/Resources/NRD.rc"
        TARGET_DIRECTORY NRD
        PROPERTIES HEADER_FILE_ONLY TRUE
    )
endif()
if(MSVC)
    target_compile_options(NRD PRIVATE /wd4834)
endif()
target_link_libraries(${PROJECT_NAME} PRIVATE NRD)
target_include_directories(
    ${PROJECT_NAME}
    SYSTEM
    PRIVATE "${CMAKE_SOURCE_DIR}/extern/NRD/Include"
)
