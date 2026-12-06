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
                "InteriorInjectCS", "InteriorProbeCS", "InteriorPublishCS")}
            self.assertEqual(rc_shaders, expected)
            variants = [dict(r["defines"]) for r in se if r["source"] == "DeferredCompositeCS.hlsl"
                        and "RADIANCE_CASCADES" in dict(r["defines"])]
            self.assertEqual(len(variants), 6)
            self.assertEqual({("SSGI" in d, "SSGI_AO_ONLY" in d, "INTERIOR" in d) for d in variants},
                             {(ssgi, ao, interior) for ssgi, ao in ((True, False), (True, True), (False, False))
                              for interior in (True, False)})
            self.assertFalse(any(r["source"].startswith("RadianceCascades/") or
                                 "RADIANCE_CASCADES" in dict(r["defines"]) for r in vr))


if __name__ == "__main__":
    unittest.main()
