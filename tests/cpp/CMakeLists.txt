# C++ unit tests for plugin utility code.
#
# Catch2-based. Disjoint from tests/shaders (which tests HLSL via
# ShaderTestFramework). Add test sources here for any plugin code that
# doesn't require a live DirectX device or ImGui context.

cmake_minimum_required(VERSION 4.2)

option(BUILD_CPP_TESTS "Build C++ unit tests for plugin utilities" ON)

if(NOT BUILD_CPP_TESTS)
    message(STATUS "C++ unit tests disabled")
    return()
endif()

message(STATUS "Configuring C++ unit tests...")

include(FetchContent)

# Reused by tests/shaders if that target is also enabled. FetchContent dedupes
# by name, so the same Catch2 source tree serves both.
FetchContent_Declare(
    catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.11.0
)
FetchContent_MakeAvailable(Catch2)

# MSVC 14.50+ (VS 2026) ICE workaround copied from tests/shaders.
if(MSVC AND MSVC_VERSION GREATER_EQUAL 1950)
    if(TARGET Catch2)
        target_compile_options(Catch2 PRIVATE /Od)
    endif()
endif()

find_package(nlohmann_json CONFIG REQUIRED)
find_package(imgui CONFIG REQUIRED)
# SphericalHarmonics uses the float2/3/4 = DirectX::SimpleMath::* aliases.
find_package(directxtk CONFIG REQUIRED)
# Input.h uses magic_enum for device enum handling.
find_package(magic_enum CONFIG REQUIRED)
find_package(xxHash CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(unordered_dense CONFIG REQUIRED)
# test_generationclaim.cpp uses <thread>/<latch>; MSVC links this in
# implicitly, but Threads::Threads keeps the target portable to other toolchains.
find_package(Threads REQUIRED)

set(screenshot_test_sources
    test_screenshot_sequence.cpp
    test_screenshot_png.cpp
    test_screenshot_worker.cpp
    test_screenshot_burst_adapter.cpp
    test_screenshot_burst_policy.cpp
    "${CMAKE_SOURCE_DIR}/src/Utils/FileDigest.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/Screenshot/Service.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/Screenshot/Storage.cpp"
)

add_executable(
    cpp_tests
    test_main.cpp
    test_antilag2.cpp
    ${screenshot_test_sources}
    test_bootsnapshot.cpp
    test_dynamicnearclip.cpp
    test_camera_reprojection.cpp
    test_projection_math.cpp
    test_dlssg_dynamic.cpp
    test_dlssg_preset.cpp
    test_runtimeupscalerpolicy.cpp
    test_vrapi_transition.cpp
    test_vrapi_abi.cpp
    test_osapi.cpp
    test_shadertasksteps.cpp
    test_subrect.cpp
    test_gaze_math.cpp
    test_perfutils.cpp
    test_restartsettings.cpp
    test_sphericalharmonics.cpp
    test_input.cpp
    test_stringutils.cpp
    test_isl_radiusmath.cpp
    test_lightingownership.cpp
    test_lightplacer_text.cpp
    test_shadowcaster_math.cpp
    test_lodshadow_update_budget.cpp
    test_atmospherelutcache.cpp
    test_water_reflection_schedule.cpp
    test_cloud_capture_window.cpp
    test_gpupassnames.cpp
    test_atlas_allocator.cpp
    test_skin_legacy_textures.cpp
    test_skin_material.cpp
    test_mathutils.cpp
    test_vertexdecode.cpp
    test_capsule_fit.cpp
    test_preset_helpers.cpp
    test_snowcover_math.cpp
    test_snowdeformation_math.cpp
    test_rain_texture_footprint.cpp
    test_rain_math.cpp
    test_real_rain_motion.cpp
    test_rain_model.cpp
    test_real_rain_drop_anchor.cpp
    test_llf_sanitize.cpp
    test_llf_sun_shadows.cpp
    test_local_contact_settings.cpp
    test_litregion.cpp
    test_interior_sun_intensity.cpp
    test_interior_sun_windows.cpp
    test_litcap.cpp
    test_passchainguard.cpp
    test_shadowdrawgate.cpp
    test_hdr_png_metadata.cpp
    test_cacheinvalidation.cpp
    test_compilededupe.cpp
    test_compilethreadlimit.cpp
    test_shadercompileflags.cpp
    test_shaderdescriptor.cpp
    test_contenthash.cpp
    test_shadercachemanifest.cpp
    test_shadercostestimate.cpp
    test_shadercontentstore.cpp
    test_featureflipimpact.cpp
    test_devbenchnotices.cpp
    test_shadercacheclear.cpp
    test_asyncshaderset.cpp
    test_generationclaim.cpp
    test_dx12_runtime_tasks.cpp
    test_dx12_scene_prep.cpp
    test_framelatch.cpp
    test_revisioncache.cpp
    test_lastupload.cpp
    test_render_extent.cpp
    test_dlssg_input_fence.cpp
    test_lightattachgate.cpp
    test_childslots.cpp
    test_pointersearch.cpp
    test_splitlatchbackoff.cpp
    test_shaderinclude.cpp
    test_pathkey.cpp
    test_settingspatch.cpp
    test_weatheridparser.cpp
    test_undohistory.cpp
    test_effectsourcecompatibility.cpp
    test_effects11_settings.cpp
    test_effects11_ownership.cpp
    test_versiongate.cpp
    test_presetinclude.cpp
    test_unifiedpresets.cpp
    test_weatherstorm.cpp
    test_windfield.cpp
    test_sspp_coating_capacity.cpp
    test_sspp_coating_unwrap.cpp
    test_sspp_height_scroll.cpp
    test_sspp_idle.cpp
    test_sspp_native_particles.cpp
    test_sspp_newborn_requests.cpp
    test_sspp_pressure_filter.cpp
    test_sspp_skin_snow_melt.cpp
    test_sspp_snow_rate.cpp
    test_sspp_snow_weather.cpp
    test_sspp_weapon_trail_curve.cpp
    test_sspp_wind_readback.cpp
    test_windstorm.cpp
    test_tree_geometry_names.cpp
    test_projectile_observations.cpp
    test_swingsuppression.cpp
    test_water_cache_build.cpp
    test_water_flowmap_layout.cpp
    test_sehguard.cpp
    test_shader_lookup_cache.cpp
    test_nr_decisions.cpp
    test_nr_cadence.cpp
    test_nr_combat_pause.cpp
    test_nr_material_strength.cpp
    test_nr_material_selection.cpp
    test_nr_model_scale.cpp
    test_nr_model_reconstruction.cpp
    test_nr_peripheral_compression.cpp
    test_nr_eye_mode.cpp
    test_nr_context_profile.cpp
    test_nr_roi.cpp
    test_abcompositorstats.cpp
    test_abcomparison.cpp
    test_featurenames.cpp
    test_videomemoryledger.cpp
    test_prerequisitechain.cpp
    test_desktop_mirror.cpp
    test_furshellassetscan.cpp
    test_furshelllimits.cpp
    test_detailmaps_rulecache.cpp
    test_pbr_material_extensions.cpp
    test_furinertiaspring.cpp
    test_region.cpp
    test_bound_points.cpp
    test_interior_sun_depth_extension.cpp
    test_screen_rect.cpp
    test_region_overlay.cpp
    test_tablabel.cpp
    test_imguilayout.cpp
    test_control_value.cpp
    test_vr_helper_combo.cpp
    test_profiler.cpp
    test_translation_fields.cpp
    test_ui_blend_coverage.cpp
    test_isolatedcontextstate.cpp
    test_stagingreadbackring.cpp
    # Stub I18n::Get so units-under-test that call T() (Subrect's DrawEditor)
    # link without pulling the translation loader into the test binary.
    i18n_stub.cpp
    # Compile the unit-under-test directly into the test binary so we don't
    # depend on the plugin DLL build (which pulls in FFX/Streamline/etc.).
    "${CMAKE_SOURCE_DIR}/src/Profiler.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/Skin/Material/Material.cpp"
    "${CMAKE_SOURCE_DIR}/src/Utils/ActionRegistry.cpp"
    "${CMAKE_SOURCE_DIR}/src/Utils/AsyncShaderSet.cpp"
    "${CMAKE_SOURCE_DIR}/src/Utils/Subrect.cpp"
    "${CMAKE_SOURCE_DIR}/src/Utils/RegionOverlay.cpp"
    "${CMAKE_SOURCE_DIR}/src/Utils/SphericalHarmonics.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/PerformanceOverlay/ABTesting/ABCompositorStats.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/PerformanceOverlay/ABTesting/ABComparison.cpp"
    "${CMAKE_SOURCE_DIR}/src/Menu/DesktopMirrorDrawData.cpp"
    "${CMAKE_SOURCE_DIR}/src/Utils/HdrPngMetadata.cpp"
    "${CMAKE_SOURCE_DIR}/src/Utils/SehGuard.cpp"
    "${CMAKE_SOURCE_DIR}/src/Utils/SettingsKeys.cpp"
    "${CMAKE_SOURCE_DIR}/src/Utils/ShaderInclude.cpp"
    "${CMAKE_SOURCE_DIR}/src/CSEditor/UndoHistory.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/Effects11/WeatherIDParser.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/Effects11/EffectSourceCompatibility.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/Effects11/PresetInclude.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/FurShells/AssetScan.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/Wind/WindField.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/Wind/TransientWindImpulse.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/RealRain/RainModel.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/ScreenSpacePhysicalParticles/Actors/CoatingUnwrap.cpp"
    "${CMAKE_SOURCE_DIR}/src/Features/ScreenSpacePhysicalParticles/Fields/WindFieldReadback.cpp"
)

set_source_files_properties(
    "${CMAKE_SOURCE_DIR}/src/Features/Skin/Material/Material.cpp"
    PROPERTIES
        COMPILE_OPTIONS "/FI${CMAKE_CURRENT_SOURCE_DIR}/skin_material_prelude.h"
)

# CoatingUnwrap links xatlas, a test-only dependency kept off screenshot_tests_devbench.
target_link_libraries(cpp_tests PRIVATE unofficial::xatlas::xatlas)

target_include_directories(
    cpp_tests
    SYSTEM
    PRIVATE
        "${CMAKE_SOURCE_DIR}/extern/AntiLag2-SDK"
        ${BSHOSHANY_THREAD_POOL_INCLUDE_DIRS}
)

target_compile_definitions(
    cpp_tests
    PRIVATE CPP_TEST_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)

target_include_directories(cpp_tests PRIVATE "${CMAKE_SOURCE_DIR}/include")

# Exercise capture policy in both production and DevBench configurations.
add_executable(
    screenshot_tests_devbench
    test_main.cpp
    ${screenshot_test_sources}
)
target_compile_definitions(
    screenshot_tests_devbench
    PRIVATE DEVBENCH_BRIDGE_ENABLED=1
)

foreach(cpp_test_target IN ITEMS cpp_tests screenshot_tests_devbench)
    # The plugin defines the float2/3/4 = SimpleMath aliases in its PCH, which the
    # test target does not use. Force-include a tiny prelude so SphericalHarmonics
    # (and its .cpp) see those aliases without the heavy RE/SKSE PCH.
    if(MSVC)
        target_compile_options(
            ${cpp_test_target}
            PRIVATE "/FI${CMAKE_CURRENT_SOURCE_DIR}/test_prelude.h"
        )
    else()
        target_compile_options(
            ${cpp_test_target}
            PRIVATE -include "${CMAKE_CURRENT_SOURCE_DIR}/test_prelude.h"
        )
    endif()

    set_property(TARGET ${cpp_test_target} PROPERTY CXX_STANDARD 23)
    set_property(TARGET ${cpp_test_target} PROPERTY CXX_STANDARD_REQUIRED ON)

    target_include_directories(
        ${cpp_test_target}
        PRIVATE "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/package/Shaders"
    )

    target_link_libraries(
        ${cpp_test_target}
        PRIVATE
            Catch2::Catch2
            nlohmann_json::nlohmann_json
            imgui::imgui
            Microsoft::DirectXTK
            Microsoft::DirectXTex
            magic_enum::magic_enum
            xxHash::xxhash
            unordered_dense::unordered_dense
            spdlog::spdlog
            d3d11
            d3dcompiler
            bcrypt
            windowsapp
            Threads::Threads
    )

    # windows.h (pulled in via d3d11.h) defines min/max macros that break the
    # std::min<T>/std::max<T> calls in Subrect.cpp. The plugin's PCH suppresses
    # this implicitly; the test target needs it explicitly.
    target_compile_definitions(
        ${cpp_test_target}
        PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
    )
endforeach()

enable_testing()
add_test(
    NAME CppUtilTests
    COMMAND cpp_tests --reporter compact
    WORKING_DIRECTORY $<TARGET_FILE_DIR:cpp_tests>
)
set_tests_properties(CppUtilTests PROPERTIES TIMEOUT 60 LABELS "Cpp;UnitTests")

add_test(
    NAME ScreenshotDevBenchTests
    COMMAND screenshot_tests_devbench --reporter compact
    WORKING_DIRECTORY $<TARGET_FILE_DIR:screenshot_tests_devbench>
)
set_tests_properties(
    ScreenshotDevBenchTests
    PROPERTIES TIMEOUT 60 LABELS "Cpp;UnitTests;Screenshot"
)

message(STATUS "C++ unit tests configured successfully")
