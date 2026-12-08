import importlib.util
import shutil
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("build_shader_cache", ROOT / "tools/build-shader-cache.py")
builder = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(builder)


class RadianceCascadesShaderRequestsTests(unittest.TestCase):
    def test_alpha_feature_has_flat_only_shader_validation_requests(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            shutil.copytree(ROOT / "features/Radiance Cascades", root / "features/Radiance Cascades")
            (root / "package/Shaders").mkdir(parents=True)
            shutil.copyfile(ROOT / "package/Shaders/DeferredCompositeCS.hlsl",
                            root / "package/Shaders/DeferredCompositeCS.hlsl")
            (root / "src/Features").mkdir(parents=True)
            # RC is intentionally absent from the default-enabled set, but its
            # alpha shaders must still be included in flat validation.
            enabled = {"ScreenSpaceGI"}
            se = builder.default_standalone_requests([], "SE", root, enabled, set())
            vr = builder.default_standalone_requests([], "VR", root, enabled, set())
            rc_shaders = {r["source"] for r in se if r["source"].startswith("RadianceCascades/")}
            expected = {f"RadianceCascades/{name}.hlsl" for name in (
                "PrepCS", "CascadeCS", "ResolveCS", "PackCS", "FarUpdateCS", "InteriorAgeCS",
                "InteriorInjectCS", "InteriorProbeCS", "InteriorPublishCS", "DownsampleCS", "InteriorCoarsenCS",
                "AlbedoSplatCS", "AlbedoMapCS", "CORTAO/PrepassCS", "CORTAO/MainCS", "CORTAO/FilterCS", "CORTAO/TemporalCS")}
            self.assertEqual(rc_shaders, expected)
            self.assertEqual({dict(r["defines"])["COARSE_LEVEL"] for r in se
                              if r["source"] == "RadianceCascades/InteriorCoarsenCS.hlsl"}, {"1", "2"})
            self.assertEqual({dict(r["defines"])["CORTAO_SAMPLE_COUNT"] for r in se
                              if r["source"] == "RadianceCascades/CORTAO/MainCS.hlsl"}, {"8", "12", "16", "24"})
            self.assertEqual((root / "features/Radiance Cascades/Shaders/RadianceCascades/CORTAO/OccluderLUT16.dds").read_bytes()[:4], b"DDS ")
            variants = [dict(r["defines"]) for r in se if r["source"] == "DeferredCompositeCS.hlsl"
                        and "RADIANCE_CASCADES" in dict(r["defines"])]
            self.assertEqual(len(variants), 8)
            modes = ((True, False, False), (True, True, False), (True, False, True), (False, False, False))
            self.assertEqual({("SSGI" in d, "SSGI_AO_ONLY" in d, "SSGI_SPECULAR" in d, "INTERIOR" in d) for d in variants},
                             {(ssgi, ao, spec, interior) for ssgi, ao, spec in modes
                              for interior in (True, False)})
            for requests in (se, vr):
                native = [dict(r["defines"]) for r in requests if r["source"] == "DeferredCompositeCS.hlsl"
                          and "RADIANCE_CASCADES" not in dict(r["defines"])
                          and "RADIANCE_REFLECTIONS" not in dict(r["defines"])]
                self.assertEqual({("SSGI_AO_ONLY" in d, "SSGI_SPECULAR" in d, "INTERIOR" in d) for d in native},
                                 {(ao, spec, interior) for ao, spec in ((False, False), (True, False), (False, True))
                                  for interior in (True, False)})
            self.assertFalse(any(r["source"].startswith("RadianceCascades/") or
                                 "RADIANCE_CASCADES" in dict(r["defines"]) for r in vr))

    def test_far_generation_coverage_bindings_match_runtime(self):
        # The far update and resolve share PassCB but use different SRV layouts.
        # Guard against shifting the existing resolve bindings when extending generation.
        shader_dir = ROOT / "features/Radiance Cascades/Shaders/RadianceCascades"
        far = (shader_dir / "FarUpdateCS.hlsl").read_text(encoding="utf-8")
        resolve = (shader_dir / "CascadeCS.hlsl").read_text(encoding="utf-8")
        common = (shader_dir / "Common.hlsli").read_text(encoding="utf-8")
        runtime = (ROOT / "src/Features/RadianceCascades.cpp").read_text(encoding="utf-8")
        header = (ROOT / "src/Features/RadianceCascades.h").read_text(encoding="utf-8")
        self.assertIn("FarZenithDepth : register(t5)", far)
        self.assertIn("FineProbeCoverage : register(t6)", far)
        self.assertIn("FarZenithDepth : register(t21)", resolve)
        for layout in (common, header):
            self.assertRegex(layout, r"uint FarZenithEnabled;\s+uint FarCoverageEnabled;")
        self.assertIn("if (FarCoverageEnabled && SharedData::skylightingSettings.ZenithValid)", far)
        self.assertRegex(runtime, r"skylighting\.probes,\s+skylighting\.shadows,\s+[^\n]+,\s+[^\n]+,\s+nullptr,\s+"
                                  r"farCoverageActive \? skylighting\.zenithDepth : nullptr,\s+"
                                  r"farCoverageActive \? skylighting\.coverage : nullptr,")
        self.assertIn("farCoverageActive != previousFarCoverageActive", runtime)


if __name__ == "__main__":
    unittest.main()
