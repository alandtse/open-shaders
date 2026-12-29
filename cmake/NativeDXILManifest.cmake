set(NATIVE_DXIL_OUTPUT_NAMES
    ShadowRTRawSlices
    ShadowRTSoftSlices
    IlluminationPipeline
    IlluminationShadow
    IlluminationStaticGuide
    IlluminationShadowFilter
    IlluminationDenoise
    IlluminationRegeneration
    MeasureLamps
    TraceDirectLighting
    AccumulateDirectLighting
    FilterDirectLighting
    UpdateDirectVolume
    CharacterSkinning
    BuildLightClusters
    BuildStaticLightGuide
)
set(NATIVE_DXIL_RELATIVE_PATHS)
foreach(_native_name IN LISTS NATIVE_DXIL_OUTPUT_NAMES)
    list(
        APPEND NATIVE_DXIL_RELATIVE_PATHS
        "DX12NativeScene/${_native_name}.dxil"
    )
endforeach()
