# Native Scene SM6.5 RayQuery. FXC still handles only early DX11 depth capture.
if(NOT DEFINED NATIVE_SHADER_SOURCE_ROOT)
    set(NATIVE_SHADER_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
endif()
find_program(
    NATIVE_SHADOW_DXC
    NAMES dxc.exe dxc
    HINTS
        "$ENV{WindowsSdkVerBinPath}/x64"
        "C:/Program Files (x86)/Windows Kits/10/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64"
)
if(NATIVE_SHADOW_DXC)
    set(_shadow_offload_contract
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeShadowOffload.hlsli"
    )
    set(_shadow_dir "${CMAKE_CURRENT_BINARY_DIR}/DX12NativeScene")
    set(_shadow_contracts
        "${_shadow_offload_contract}"
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeLightCone.hlsli"
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeRayVisibility.hlsli"
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeShadowRT.hlsli"
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeClusterLayout.hlsli"
        "${NATIVE_SHADER_SOURCE_ROOT}/features/DX12 Native Scene/Shaders/DX12NativeScene/ShadowTrace.hlsli"
    )
    set(_shadow_rt_source
        "${NATIVE_SHADER_SOURCE_ROOT}/features/DX12 Native Scene/Shaders/DX12NativeScene/ShadowRT.hlsl6"
    )
    set(_slices_dxil "${_shadow_dir}/ShadowRTRawSlices.dxil")
    add_custom_command(
        OUTPUT "${_slices_dxil}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_shadow_dir}"
        COMMAND
            "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E main -HV 2021 -O3
            ${NATIVE_SHADER_VALIDATION_FLAGS} -D NATIVE_RT_QUALITY=4 -D
            NATIVE_LIGHT_SLICES=1 -I
            "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders" -Fo "${_slices_dxil}"
            "${_shadow_rt_source}"
        DEPENDS "${_shadow_rt_source}" ${_shadow_contracts}
        VERBATIM
    )
    list(APPEND _shadow_outputs "${_slices_dxil}")
    set(_primary_dxil "${_shadow_dir}/TracePrimaryReceiverGrid.dxil")
    add_custom_command(
        OUTPUT "${_primary_dxil}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_shadow_dir}"
        COMMAND
            "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E PrimaryMain -HV 2021 -O3
            ${NATIVE_SHADER_VALIDATION_FLAGS} -D NATIVE_RT_QUALITY=4 -D
            NATIVE_LIGHT_SLICES=1 -I
            "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders" -Fo "${_primary_dxil}"
            "${_shadow_rt_source}"
        DEPENDS "${_shadow_rt_source}" ${_shadow_contracts}
        VERBATIM
    )
    list(APPEND _shadow_outputs "${_primary_dxil}")
    # Sampled native shadow kernels. Runtime binding is introduced only after
    # geometry/opacity residency and the combined-mask consumer are ready.
    foreach(_sampled_shader IN ITEMS TraceNativeShadowMask ReconstructNativeShadowMask)
        set(_sampled_source
            "${NATIVE_SHADER_SOURCE_ROOT}/features/DX12 Native Scene/Shaders/DX12NativeScene/${_sampled_shader}.hlsl6")
        set(_sampled_dxil "${_shadow_dir}/${_sampled_shader}.dxil")
        add_custom_command(
            OUTPUT "${_sampled_dxil}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_shadow_dir}"
            COMMAND
                "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E main -HV 2021 -O3
                ${NATIVE_SHADER_VALIDATION_FLAGS} -I
                "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders" -Fo
                "${_sampled_dxil}" "${_sampled_source}"
            DEPENDS
                "${_sampled_source}"
                "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeShadowReceiver.hlsli"
                "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeLightSampling.hlsli"
                "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeLightCone.hlsli"
                "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeShadowOutput.hlsli"
            VERBATIM
        )
        list(APPEND _shadow_outputs "${_sampled_dxil}")
    endforeach()

    set(_character_source
        "${NATIVE_SHADER_SOURCE_ROOT}/features/DX12 Native Scene/Shaders/DX12NativeScene/CharacterSkinning.hlsl6"
    )
    set(_character_dxil "${_shadow_dir}/CharacterSkinning.dxil")
    add_custom_command(
        OUTPUT "${_character_dxil}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_shadow_dir}"
        COMMAND
            "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E main -HV 2021 -O3
            ${NATIVE_SHADER_VALIDATION_FLAGS} -Fo "${_character_dxil}"
            "${_character_source}"
        DEPENDS "${_character_source}"
        VERBATIM
    )
    list(APPEND _shadow_outputs "${_character_dxil}")
    set(_cluster_source
        "${NATIVE_SHADER_SOURCE_ROOT}/features/DX12 Native Scene/Shaders/DX12NativeScene/BuildLightClusters.hlsl6"
    )
    set(_cluster_dxil "${_shadow_dir}/BuildLightClusters.dxil")
    add_custom_command(
        OUTPUT "${_cluster_dxil}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_shadow_dir}"
        COMMAND
            "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E main -HV 2021 -O3
            ${NATIVE_SHADER_VALIDATION_FLAGS} -I
            "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders" -Fo
            "${_cluster_dxil}" "${_cluster_source}"
        DEPENDS
            "${_cluster_source}"
            "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeClusterLayout.hlsli"
        VERBATIM
    )
    list(APPEND _shadow_outputs "${_cluster_dxil}")
    set(_fog_source
        "${NATIVE_SHADER_SOURCE_ROOT}/features/DX12 Native Scene/Shaders/DX12NativeScene/TraceFogVisibility.hlsl6"
    )
    set(_fog_dxil "${_shadow_dir}/TraceFogVisibility.dxil")
    add_custom_command(
        OUTPUT "${_fog_dxil}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_shadow_dir}"
        COMMAND
            "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E main -HV 2021 -O3
            ${NATIVE_SHADER_VALIDATION_FLAGS} -I
            "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders" -Fo "${_fog_dxil}"
            "${_fog_source}"
        DEPENDS
            "${_fog_source}"
            "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeClusterLayout.hlsli"
            "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeFogPublication.hlsli"
            ${_shadow_contracts}
        VERBATIM
    )
    list(APPEND _shadow_outputs "${_fog_dxil}")
    add_custom_target(DX12NativeShadowDXIL DEPENDS ${_shadow_outputs})
    add_dependencies(${PROJECT_NAME} DX12NativeShadowDXIL)
    if(DEFINED AIO_DIR)
        set(_shadow_aio_outputs)
        foreach(_dxil IN LISTS _shadow_outputs)
            get_filename_component(_name "${_dxil}" NAME)
            set(_aio_dxil "${AIO_DIR}/Shaders/DX12NativeScene/${_name}")
            add_custom_command(
                OUTPUT "${_aio_dxil}"
                COMMAND
                    ${CMAKE_COMMAND} -E make_directory
                    "${AIO_DIR}/Shaders/DX12NativeScene"
                COMMAND
                    ${CMAKE_COMMAND} -E copy_if_different "${_dxil}"
                    "${_aio_dxil}"
                DEPENDS "${_dxil}"
                VERBATIM
            )
            list(APPEND _shadow_aio_outputs "${_aio_dxil}")
        endforeach()
        add_custom_target(DX12NativeShadowAIO DEPENDS ${_shadow_aio_outputs})
        add_dependencies(DX12NativeShadowAIO DX12NativeShadowDXIL)
        if(TARGET prepare_shaders)
            add_dependencies(DX12NativeShadowAIO prepare_shaders)
        endif()
        if(TARGET PREPARE_AIO)
            add_dependencies(DX12NativeShadowAIO PREPARE_AIO)
        endif()
    endif()
    install(
        FILES ${_shadow_outputs}
        DESTINATION "Shaders/DX12NativeScene"
        COMPONENT Shaders
    )
else()
    message(
        WARNING
        "DXC not found; Native Scene raw shadowmask bytecode unavailable"
    )
endif()
