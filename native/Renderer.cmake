include(FetchContent)

function(configure_native_renderer plugin)
    find_package(Git REQUIRED)
    set(pin c49cfc3f8481fcfd0a5839d96a06f29b9931e520)
    FetchContent_Declare(
        os_sdx
        GIT_REPOSITORY https://github.com/edgy-the-hedgy/skyrimDX12.git
        GIT_TAG ${pin}
        GIT_SUBMODULES ""
        SOURCE_SUBDIR _source_only
    )
    FetchContent_MakeAvailable(os_sdx)

    set(root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
    set(signature "${pin}")
    set(patches)
    foreach(part IN ITEMS geometry materials surface host)
        set(patch "${root}/patches/${part}.patch")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}")
        file(SHA256 "${patch}" hash)
        string(APPEND signature "${hash}")
        list(APPEND patches "${patch}")
    endforeach()
    string(SHA256 signature "${signature}")
    string(SUBSTRING "${signature}" 0 16 bundle)
    set(base "${CMAKE_CURRENT_BINARY_DIR}/native")
    set(src "${base}/src-${bundle}")
    set(bin "${base}/build-${bundle}")
    if(NOT EXISTS "${src}/.ready")
        file(MAKE_DIRECTORY "${src}")
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${os_sdx_SOURCE_DIR}" archive
                --format=tar "--output=${base}/${bundle}.tar" "${pin}"
            COMMAND_ERROR_IS_FATAL ANY
        )
        file(ARCHIVE_EXTRACT INPUT "${base}/${bundle}.tar" DESTINATION "${src}")
        file(REMOVE "${base}/${bundle}.tar")
        # Isolate git apply from the parent worktree, including in-tree builds.
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" init --quiet
            WORKING_DIRECTORY "${src}" COMMAND_ERROR_IS_FATAL ANY
        )
        foreach(patch IN LISTS patches)
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" -c core.autocrlf=false apply --whitespace=nowarn "${patch}"
                WORKING_DIRECTORY "${src}" COMMAND_ERROR_IS_FATAL ANY
            )
        endforeach()
        file(TOUCH "${src}/.ready")
    endif()

    # This profile owns primary visibility. Provider integration is independent.
    set(SDX_FSR OFF)
    set(SDX_TESTS OFF)
    set(SDX_DXR_PREVIEW OFF)
    set(SDX_TRACY ${TRACY_SUPPORT})
    add_subdirectory("${src}" "${bin}" EXCLUDE_FROM_ALL)
    get_directory_property(programs DIRECTORY "${src}" DEFINITION programs)
    if(NOT programs)
        message(FATAL_ERROR "The pinned viewer did not publish its shader targets")
    endif()
    set(entries "")
    foreach(program IN LISTS programs)
        get_filename_component(name "${program}" NAME)
        string(APPEND entries "    L\"${name}\",\n")
    endforeach()
    configure_file("${root}/NativeBundle.h.in" "${base}/NativeBundle.h" @ONLY)

    add_library(OSSceneObserver STATIC "${src}/adapter/Observer.cpp")
    target_compile_features(OSSceneObserver PRIVATE cxx_std_23)
    target_link_libraries(OSSceneObserver PRIVATE CommonLibSSE::CommonLibSSE)
    target_compile_definitions(OSSceneObserver PRIVATE SDX_ENABLE_OBSERVATION=1 NOMINMAX)
    target_include_directories(OSSceneObserver PRIVATE "${PROJECT_SOURCE_DIR}/src/Features/DX12")
    target_compile_options(OSSceneObserver PRIVATE /bigobj /utf-8 /EHsc)
    target_compile_definitions(${plugin} PRIVATE OS_NATIVE_RENDERER=1)
    target_include_directories(${plugin} PRIVATE "${base}")
    target_link_libraries(${plugin} PRIVATE OSSceneObserver)
    add_dependencies(${plugin} SkyrimDX12)

    set(dest "SKSE/Plugins/CommunityShaders/Native/${bundle}")
    set(license "${src}/LICENSE" "${src}/adapter/HOST-PERMISSION.md")
    set(OS_NATIVE_DEST "${dest}" PARENT_SCOPE)
    set(OS_NATIVE_LICENSE "${license}" PARENT_SCOPE)
    set(OS_NATIVE_PROGRAMS "${programs}" PARENT_SCOPE)
    set(OS_NATIVE_PAYLOAD SkyrimDX12 NativeShaders "$<TARGET_FILE:SkyrimDX12>" ${programs} ${license} PARENT_SCOPE)
    set(OS_NATIVE_STAGE
        COMMAND ${CMAKE_COMMAND} -E make_directory "${AIO_DIR}/${dest}/shaders"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:SkyrimDX12>" ${license} "${AIO_DIR}/${dest}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${programs} "${AIO_DIR}/${dest}/shaders"
        PARENT_SCOPE
    )
endfunction()

function(install_native_renderer)
    install(FILES "$<TARGET_FILE:SkyrimDX12>" ${OS_NATIVE_LICENSE} DESTINATION "${OS_NATIVE_DEST}" COMPONENT SKSE)
    install(FILES ${OS_NATIVE_PROGRAMS} DESTINATION "${OS_NATIVE_DEST}/shaders" COMPONENT SKSE)
endfunction()
