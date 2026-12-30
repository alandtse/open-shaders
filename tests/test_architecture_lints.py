import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class ArchitectureLintTests(unittest.TestCase):
    def test_dynamic_gpu_passes_are_limited_to_names_built_at_run_time(self):
        # CS_GPU_PASS_DYNAMIC allocates per call: fixed names use CS_GPU_PASS, _SELECT or _INDEXED.
        allowed = {
            "src/Features/Effects11.cpp": 2,
            "src/Features/Effects11/EffectManager.cpp": 1,
            "src/Features/Effects11/Effects/Effect.cpp": 1,
            "src/Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.cpp": 4,
        }
        found = {}
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix not in {".cpp", ".h"} or path.name == "GpuPass.h":
                continue
            count = path.read_text(encoding="utf-8", errors="replace").count("CS_GPU_PASS_DYNAMIC(")
            if count:
                found[path.relative_to(ROOT).as_posix()] = count
        self.assertEqual(found, allowed)

    # Util::CompileShader, LazyShader and D3DCompile stop the game while they compile. Only lower these counts.
    BLOCKING_COMPILES = {
        "src/Deferred.h": 2,
        "src/Features/DynamicCubemaps.h": 9,
        "src/Features/Effects11/EffectManager.cpp": 7,
        "src/Features/Effects11/Effects/ENBAdaptation.cpp": 1,
        "src/Features/Effects11/Effects/Effect.cpp": 2,
        "src/Features/Effects11/TextureManager.cpp": 2,
        "src/Features/Effects11.cpp": 5,
        "src/Features/ExponentialHeightFog.h": 10,
        "src/Features/ExtendedMaterials/HeightPyramidCache.cpp": 1,
        "src/Features/ExtendedMaterials/TerrainVT.cpp": 1,
        "src/Features/ExtendedMaterials/TerrainVTBake.cpp": 2,
        "src/Features/ExtendedMaterials/TerrainVTCompress.cpp": 1,
        "src/Features/GrassCollision.h": 1,
        "src/Features/GrassOptimizations/GrassMeshLibrary.cpp": 1,
        "src/Features/GrassOptimizations.h": 1,
        "src/Features/HDRDisplay.cpp": 2,
        "src/Features/IBL.h": 1,
        "src/Features/InteriorSunOpenings.cpp": 7,
        "src/Features/InteriorSunWindows.cpp": 6,
        "src/Features/LightLimitFix/ShadowAtlas.cpp": 4,
        "src/Features/LightLimitFix.h": 4,
        "src/Features/LinearLighting.cpp": 1,
        "src/Features/LODShadows.cpp": 3,
        "src/Features/LODShadows.h": 4,
        "src/Features/PostProcessing.cpp": 2,
        "src/Features/ReverseZ.cpp": 3,
        "src/Features/ScreenshotFeature.cpp": 1,
        "src/Features/ScreenSpaceGI.cpp": 1,
        "src/Features/ScreenSpaceShadows.h": 1,
        "src/Features/Skylighting.cpp": 1,
        "src/Features/SnowDeformation.cpp": 13,
        "src/Features/SubsurfaceScattering.h": 5,
        "src/Features/TerrainBlending.h": 3,
        "src/Features/TerrainShadows.h": 1,
        "src/Features/UnderwaterDepthOfField.cpp": 2,
        "src/Features/Upscaling/FoveatedRender/Core.cpp": 3,
        "src/Features/Upscaling/FoveatedRender/Core.h": 1,
        "src/Features/Upscaling/NeuralRendering.cpp": 4,
        "src/Features/Upscaling/PerfMode/Core.cpp": 3,
        "src/Features/Upscaling/RainLayer.h": 1,
        "src/Features/Upscaling/RCAS/RCAS.cpp": 1,
        "src/Features/Upscaling.h": 7,
        "src/Features/VolumetricShadows.h": 4,
        "src/Features/VR/DynamicNearClip.cpp": 1,
        "src/Features/VR/StereoBlend.cpp": 4,
        "src/Features/VRStereoOptimizations.cpp": 9,
        "src/Features/Wind/Grass/GrassWindState.h": 1,
        "src/Features/Wind/Trees/TreeWindState.h": 2,
        "src/HiZPyramid.cpp": 2,
        "src/Menu/BackgroundBlur.cpp": 1,
        "src/ShaderCache.cpp": 6,
        "src/ShaderCache.h": 1,
        "src/ShaderTools/ShaderCompiler.cpp": 1,
        "src/TruePBR.cpp": 1,
        "src/Utils/D3D.cpp": 4,
        "src/Utils/D3D.h": 2,
        "src/Utils/LazyShader.h": 2,
        "src/Utils/TexturePreview.cpp": 1,
    }

    def test_new_shaders_compile_on_the_queue(self):
        blocking = re.compile(r"(?<!SShaderCache::)\b(?:CompileShader(?:Blob)?\s*\(|LazyShader<|(?:CompileStandaloneBlobCached|D3DCompile\w*)\s*\()")
        found = {}
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix in {".cpp", ".h", ".inl"}:
                count = len(blocking.findall(path.read_text(encoding="utf-8", errors="replace")))
                if count:
                    found[path.relative_to(ROOT).as_posix()] = count
        added = {path: count for path, count in found.items() if count > self.BLOCKING_COMPILES.get(path, 0)}
        self.assertEqual(added, {}, "queue these shaders with Util::AsyncShaderSet: a blocking compile looks like a hung game")
        self.assertEqual(found, self.BLOCKING_COMPILES, "fewer blocking compiles than listed: lower the counts here")

    # Shared or engine code: its passes and resources belong to no feature.
    NAMES_WITHOUT_A_FEATURE = {
        "BackgroundBlur",
        "Deferred",
        "Engine",
        "HiZPyramid",
        "IconLoader",
        "LandscapeSeamsFix",
        "OverlayRenderer",
        "ShaderCompiler",
        "ShadowmapCascadeRasterizerFix",
        "State",
        "Subrect",
        "TerrainHeightMap",
        "TexturePreview",
        "UI",
        "UnifiedPresetCatalog",
        "Utility",
        "Water",
    }

    NAMES_WITHOUT_A_PREFIX = {"EditorUI", "Effects", "TexturePreview", "blur 1", "blur 2", "downsample"}

    def test_pass_and_resource_names_resolve_to_a_feature(self):
        # A name nobody owns is missing from its feature's cost chip and video memory.
        source = {path: path.read_text(encoding="utf-8", errors="replace") for path in sorted((ROOT / "src").rglob("*")) if path.suffix in {".cpp", ".h", ".inl"} and path.name != "GpuPass.h"}
        named = r"\b(?:CS_GPU_PASS\w*|SetResourceName|Create\w*Texture\w*|(?:Buffer|ConstantBuffer|StructuredBuffer|Texture[123]D|WrappedResource)>?)"
        literal = r'"(?:[^"\\]|\\.)*"'
        arguments = ""
        for _ in range(4):
            arguments = rf'(?:[^()"]|{literal}|\({arguments}\))*'
        short_names = set()
        prefixes = set()
        unprefixed = set()
        for text in source.values():
            short_names.update(re.findall(r'GetShortName\(\)[^"{]*override\s*\{\s*return\s+"(\w+)"', text))
            for call in re.findall(rf"{named}\(({arguments})\)", text):
                prefixes.update(re.findall(r'"(\w+)::', call))
                unprefixed.update(re.findall(r'"(\w[\w ]*)"', call))
        aliases = dict(re.findall(r'Alias\{ "(\w+)", "(\w+)" \}', source[ROOT / "src/Utils/FeatureNames.h"]))
        self.assertEqual(set(aliases.values()) - short_names, set(), "aliases in Utils/FeatureNames.h must name a real feature")
        self.assertEqual(set(aliases) & short_names, set(), "these are features already and need no alias")
        self.assertEqual(prefixes - short_names - set(aliases), self.NAMES_WITHOUT_A_FEATURE, "start the name with the feature's short name, or add an alias in Utils/FeatureNames.h")
        self.assertEqual(unprefixed, self.NAMES_WITHOUT_A_PREFIX, "name passes and resources Feature::Name")

    def test_eye_count_and_width_use_the_shared_helpers(self):
        # Hand-rolled eye math drifts per feature: use Util::EyeCount()/EyeWidth() (Utils/Game.h).
        eyes = r"(?:2u?|2\.0f|0\.5f|k\w*EyeCount)"
        flat = r"(?:1u?|1\.0f)"
        idiom = re.compile(rf"(?<!!)isVR\s*\?\s*{eyes}\s*:\s*{flat}|!\s*[\w:]*isVR\s*\?\s*{flat}\s*:\s*{eyes}")
        offenders = []
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix not in {".cpp", ".h"} or path.name == "Game.h":
                continue
            if idiom.search(path.read_text(encoding="utf-8", errors="replace")):
                offenders.append(path.relative_to(ROOT).as_posix())
        self.assertEqual(offenders, [])

    def test_screen_size_comes_from_the_render_target_not_graphics_state(self):
        # In VR graphicsState->screenWidth/Height is the desktop preview window: use globals::state->screenSize.
        idiom = re.compile(r"graphicsState\s*(?:->|\.)\s*screen(?:Width|Height)")
        offenders = []
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix not in {".cpp", ".h"}:
                continue
            code = "\n".join(line for line in path.read_text(encoding="utf-8", errors="replace").splitlines() if not line.lstrip().startswith("//"))
            if idiom.search(code):
                offenders.append(path.relative_to(ROOT).as_posix())
        self.assertEqual(offenders, [])

    # Classes whose VR layout differs from the flat one (or sits at offset 0): GetRuntimeData() reads the wrong
    # bytes in VR. Receivers are matched by variable name.
    VR_LAYOUT_RECEIVERS = re.compile(r"\b(?:\w*[sS]hadowState|\w*[cC]amera|\w*[iI]mageSpaceManager)(?:->|\.)GetRuntimeData\(\)")
    VR_BRANCH_MARKERS = re.compile(r"isVR|IsVR|GetVRRuntimeData|GET_INSTANCE_MEMBER|GET_CROSSVR_RUNTIME_MEMBER")
    VR_BRANCH_WINDOW = 6
    # Members at the same offset in both layouts, so the flat accessor is correct in VR.
    VR_LAYOUT_SAFE = re.compile(r"GetRuntimeData\(\)\.(?:PSResourceModifiedBits)\b")
    # Reads reached only on flat (an isVR early return or else branch further than the window above), keyed by file
    # and exact line so edits elsewhere do not shift them.
    FLAT_ONLY_READS = {
        "src/Features/InteriorSun.cpp": {"auto& matrix = camera.GetRuntimeData().worldToCam;"},
        "src/Features/InteriorSunWindows.cpp": {
            "auto& state = globals::game::shadowState->GetRuntimeData();",
            "auto& depth = camera.GetRuntimeData().worldToCam[2];",
        },
    }

    def test_flat_runtime_data_is_not_read_without_a_vr_branch(self):
        # NiCamera, PlayerCamera and ImageSpaceManager have VR offset 0; RendererShadowState moves members.
        offenders = []
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix not in {".cpp", ".h"}:
                continue
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
            for index, line in enumerate(lines):
                if line.lstrip().startswith("//") or not self.VR_LAYOUT_RECEIVERS.search(line):
                    continue
                relative = path.relative_to(ROOT).as_posix()
                if self.VR_LAYOUT_SAFE.search(line) or line.strip() in self.FLAT_ONLY_READS.get(relative, ()):
                    continue
                window = lines[max(0, index - self.VR_BRANCH_WINDOW) : index + 1]
                if not any(self.VR_BRANCH_MARKERS.search(text) for text in window):
                    offenders.append(f"{relative}:{index + 1}")
        self.assertEqual(offenders, [])

    def test_render_target_counts_are_not_flat_totals(self):
        # VR has more render targets and depth stencils than flat (VR sun passes use depth targets 17 and 18), so
        # a bound against kTOTAL rejects them: use Util::GetRenderTargetCount() / GetDepthStencilCount() (Utils/D3D.h).
        # Equality against kTOTAL is a "none" marker, and kTOTAL is a real target in VR, so only bounds are flagged.
        total = r"RE::RENDER_TARGETS(?:_DEPTHSTENCIL)?::kTOTAL"
        idiom = re.compile(rf"(?:[<>]=?\s*{total}\b)|(?:\b{total}\s*[<>]=?)")
        offenders = []
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix not in {".cpp", ".h"}:
                continue
            for index, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines()):
                if not line.lstrip().startswith("//") and idiom.search(line):
                    offenders.append(f"{path.relative_to(ROOT).as_posix()}:{index + 1}")
        self.assertEqual(offenders, [])

    def test_shaders_use_the_shared_eye_count(self):
        # A per-shader `#ifdef VR eyeCount = 2` duplicates kEyeCount in Common/StereoEye.hlsli.
        idiom = re.compile(r"(?:eyeCount|EyeCount)\s*=\s*[12]\s*;")
        offenders = []
        for base in (ROOT / "features", ROOT / "package/Shaders"):
            for path in sorted(base.rglob("*.hl*")):
                if path.name == "StereoEye.hlsli":
                    continue
                if idiom.search(path.read_text(encoding="utf-8", errors="replace")):
                    offenders.append(path.relative_to(ROOT).as_posix())
        self.assertEqual(offenders, [])

    def test_skylighting_warmup_covers_shader_confidence_fade(self):
        # A warmup shorter than the shader's fadeInThreshold shows half-faded probes after a reset.
        shader = (ROOT / "features/Skylighting/Shaders/Skylighting/UpdateProbesCS.hlsl").read_text(encoding="utf-8")
        header = (ROOT / "src/Features/Skylighting.h").read_text(encoding="utf-8")
        samples = int(re.search(r"fadeInThreshold = (\d+)", shader).group(1))
        frames = int(re.search(r"probeHistoryWarmupFrames = (\d+)", header).group(1))
        self.assertGreaterEqual(frames, 4 * samples)
        self.assertEqual(frames % 4, 0)

    # How each Post Processing shader folder handles the side-by-side VR target. A new folder fails
    # until classified here and in docs/development/vr-eye-handling.md.
    POST_PROCESSING_STEREO = {
        "Border": "stereo",
        "Camera": "stereo",
        "Composite": "stereo",
        "DoF": "stereo",
        "LensFlare": "stereo",
        "LocalExposure": "stereo",
        "MotionBlur": "stereo",
        "Vignette": "stereo",
        "PhysicalLensFlare": "eye-local",
        "PhysicalLensImaging": "eye-local",
        "ColorGrading": "per-pixel",
        "HistogramAutoExposure": "global",
        "CODBloom": "stereo",
        "PhysicalGlare": "eye-local",
    }

    def test_post_processing_shaders_declare_their_vr_stereo_handling(self):
        shaders = ROOT / "features/Post Processing/Shaders/PostProcessing"
        folders = {p.name for p in shaders.iterdir() if p.is_dir()}
        self.assertEqual(folders, set(self.POST_PROCESSING_STEREO), "classify new folders in POST_PROCESSING_STEREO")
        for folder, kind in self.POST_PROCESSING_STEREO.items():
            text = "".join(
                p.read_text(encoding="utf-8", errors="replace")
                for p in (shaders / folder).rglob("*")
                if p.suffix in {".hlsl", ".hlsli"}
            )
            uses_stereo = "Stereo::" in text or "StereoEye.hlsli" in text
            if kind == "stereo":
                self.assertTrue(uses_stereo, f"{folder} is declared stereo but never converts eye UVs")
            elif kind in {"per-pixel", "global"}:
                self.assertFalse(uses_stereo, f"{folder} is declared {kind} but uses stereo helpers: reclassify it")
        for source in ("PhysicalLens", "PhysicalGlare"):
            text = (ROOT / f"src/Features/PostProcessing/{source}.cpp").read_text(encoding="utf-8")
            self.assertIn("eyeCount", text, f"{source} eye-local shaders need the per-eye dispatch loop")

    def test_workflows_pin_one_hlslkit_commit(self):
        # A copy left behind on a bump tests or ships against a different compiler wrapper.
        pins = {pin for path in (ROOT / ".github").rglob("*.y*ml")
                for pin in re.findall(r"hlslkit\.git@(\w+)", path.read_text(encoding="utf-8"))}
        self.assertEqual(len(pins), 1, pins)


if __name__ == "__main__":
    unittest.main()
