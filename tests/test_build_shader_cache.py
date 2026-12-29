import importlib.util
import json
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
from pathlib import Path

if importlib.util.find_spec("hlslkit") is None:
    raise unittest.SkipTest("hlslkit is not installed")

ROOT = Path(__file__).parents[1]
SPEC = importlib.util.spec_from_file_location("build_shader_cache", ROOT / "tools/build-shader-cache.py")
builder = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(builder)
VALIDATOR_SPEC = importlib.util.spec_from_file_location("runtime_shaders", ROOT / "tools/validate-runtime-shaders.py")
validator = importlib.util.module_from_spec(VALIDATOR_SPEC)
VALIDATOR_SPEC.loader.exec_module(validator)


class FakeFxc:
    """Stands in for subprocess.run(fxc): writes the /P text or the /Fo blob a real compile would."""

    BLOB = b"DXBC"

    def __init__(self, preprocess=None, stderr="", blob=None):
        self.preprocess = preprocess or (lambda command: "|".join(arg for arg in command if arg.startswith("/D")))
        self.stderr = stderr
        self.blob = blob or (lambda command: self.BLOB)
        self.commands = []

    @property
    def compiled(self):
        return [Path(command[command.index("/Fo") + 1]) for command in self.commands]

    def __call__(self, command, **_):
        if "/P" in command:
            Path(command[command.index("/P") + 1]).write_text(self.preprocess(command), encoding="utf-8")
        else:
            self.commands.append(command)
            self.compiled[-1].write_bytes(self.blob(command))
        return Mock(returncode=0, stdout="", stderr=self.stderr)


class ShaderCacheManifestTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.cache = self.root / "ShaderCache"
        self.cache.mkdir()
        self.shaders = self.root / "Shaders"
        self.shaders.mkdir()
        self.config = self.root / "config.yaml"

    def write_config(self, source="Lighting.hlsl", stage="PSHADER", entries=None, common=None):
        self.config.write_text(json.dumps({"shaders": [{"file": source, "configs": {stage: {
            "common_defines": common or [],
            "entries": entries or [{"entry": "Lighting:Pixel:1", "defines": ["ALPHA"]}],
        }}}]}), encoding="utf-8")

    def test_info_ini_records_default_compile_flags(self):
        features = self.root / "stage" / "Features"
        features.mkdir(parents=True)
        (features / "Sample.ini").write_text("[Info]\nVersion = 1-0-0\n", encoding="utf-8")
        builder.write_info_ini(self.cache, self.root / "stage", "1-7-1-0", "SE")
        text = (self.cache / "Info.ini").read_bytes().decode("utf-8-sig")
        self.assertIn("PluginVersion = 1-7-1-0\r\nCompileFlags = pp=0;afc=0\r\nRuntime = SE\r\n", text)
        self.assertIn("RequireDigestForReuse = false\r\n", text)
        self.assertIn("[Sample]\r\nEnabled = true\r\nVersion = 1-0-0", text)

    def test_companion_disable_retains_the_loaded_version(self):
        features = self.shaders / "Features"
        features.mkdir()
        (features / "Companion.ini").write_text("[Info]\nVersion = 1-0-0\n", encoding="utf-8")
        with patch.object(builder, "DEFAULT_DISABLED_COMPANION_FEATURES", {"Companion"}):
            builder.write_info_ini(self.cache, self.shaders, "2-19-0-0", "SE", disabled_stems={"Companion"})
        self.assertIn("[Companion]\r\nEnabled = false\r\nVersion = 1-0-0",
                      (self.cache / "Info.ini").read_bytes().decode("utf-8-sig"))

    def test_key_matches_runtime_sort_values_and_trailing_space(self):
        self.write_config(common=["ZETA", "SHADOWSPLITCOUNT=3", "EMPTY=", "PSHADER", "VR",
                                  "D3DCOMPILE_DEBUG", "D3DCOMPILE_SKIP_OPTIMIZATION"])
        self.assertEqual(builder.cache_shader_permutations(self.config, "SE"), {
            "Lighting/1.pso": ("Lighting.hlsl", "Lighting:Pixel:ALPHA EMPTY SHADOWSPLITCOUNT=3 ZETA ")})

    def test_hlslkit_compute_stage_key_maps_to_compute_class(self):
        self.write_config(source="DeferredCompositeCS.hlsl", stage="CSHADER",
                          entries=[{"entry": "DeferredCompositeCS:Compute:1", "defines": ["COMPUTESHADER", "ALPHA"]}])
        self.assertEqual(builder.cache_shader_permutations(self.config, "SE"), {
            "DeferredCompositeCS/1.cso": ("DeferredCompositeCS.hlsl", "DeferredCompositeCS:Compute:ALPHA ")})

    def test_imagespace_uses_runtime_technique_and_keeps_source(self):
        for runtime, descriptor in (("SE", "72"), ("VR", "75")):
            with self.subTest(runtime=runtime):
                self.write_config(source="ISCompositeLensFlareVolumetricLighting.hlsl", stage="VSHADER",
                                  entries=[{"entry": f"ImageSpace:Vertex:{descriptor}", "defines": ["VL"]}])
                self.assertEqual(builder.cache_shader_permutations(self.config, runtime), {
                    f"ISCompositeVolumetricLighting/{descriptor}.vso": (
                        "ISCompositeLensFlareVolumetricLighting.hlsl", "ISCompositeVolumetricLighting:Vertex:VL ")})

    def test_conflicting_blob_defines_are_rejected(self):
        self.write_config(entries=[{"entry": "Lighting:Pixel:1", "defines": [define]}
                                   for define in ("ALPHA", "BETA")])
        with self.assertRaisesRegex(ValueError, "Conflicting shader permutations"):
            builder.cache_shader_permutations(self.config, "SE")

    def test_unmapped_vr_imagespace_keeps_its_source_name(self):
        self.write_config(source="ISFullScreenVR.hlsl", stage="VSHADER",
                          entries=[{"entry": "ImageSpace:Vertex:81", "defines": []}])
        self.assertEqual(builder.cache_shader_permutations(self.config, "VR"), {
            "ISFullScreenVR/81.vso": ("ISFullScreenVR.hlsl", "ISFullScreenVR:Vertex:")})

    def test_profile_adds_only_declared_feature_to_its_shader_type(self):
        import yaml

        headers = self.root / "src/Features"
        headers.mkdir(parents=True)
        (headers / "Sun.h").write_text(
            'std::string GetShortName() override { return "Sun"; }\n'
            'std::string_view GetShaderDefineName() override { return "TEST_SUN"; }\n'
            'bool HasShaderDefine(RE::BSShader::Type shaderType) override '
            '{ return shaderType == RE::BSShader::Type::Sky; }\n', encoding="utf-8")
        self.write_config(source="Sky.hlsl", entries=[
            {"entry": "Sky:Pixel:1", "defines": []},
            {"entry": "Lighting:Pixel:1", "defines": []}])
        original = self.config.read_bytes()
        output = self.root / "profile.yaml"
        builder.filter_profile_defines(self.config, output, set(), self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        self.assertEqual(entries[0]["defines"], ["TEST_SUN"])
        self.assertEqual(entries[1]["defines"], [])
        self.assertEqual(self.config.read_bytes(), original)
        first = output.read_bytes()
        builder.filter_profile_defines(output, output, set(), self.root)
        self.assertEqual(output.read_bytes(), first)
        builder.filter_profile_defines(output, output, {"TEST_SUN"}, self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        self.assertEqual(entries[0]["defines"], [])

    def test_profile_adds_default_enabled_reverse_z_to_all_shader_types(self):
        import yaml

        headers = self.root / "src/Features"
        headers.mkdir(parents=True)
        (headers / "ReverseZ.h").write_text(
            'std::string GetShortName() override { return "ReverseZ"; }\n'
            'std::string_view GetShaderDefineName() override { return "REVERSE_Z"; }\n'
            'bool EnableReverseZBuffer = true;\n', encoding="utf-8")
        self.write_config(entries=[
            {"entry": "Lighting:Pixel:1", "defines": []},
            {"entry": "ImageSpace:Pixel:2", "defines": ["REVERSE_Z"]},
            {"entry": "Utility:Pixel:3", "defines": []}])
        original = self.config.read_bytes()
        output = self.root / "profile.yaml"
        builder.filter_profile_defines(self.config, output, set(), self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        for entry in entries:
            self.assertEqual(entry["defines"], ["REVERSE_Z"], entry["entry"])
        self.assertEqual(self.config.read_bytes(), original)
        first = output.read_bytes()
        builder.filter_profile_defines(output, output, set(), self.root)
        self.assertEqual(output.read_bytes(), first)
        builder.filter_profile_defines(output, output, {"REVERSE_Z"}, self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        for entry in entries:
            self.assertEqual(entry["defines"], [], entry["entry"])

    def test_profile_matches_default_feature_shader_options(self):
        import yaml

        headers = self.root / "src/Features"
        headers.mkdir(parents=True)
        header = headers / "Sample.h"
        header.write_text(
            'std::string GetShortName() override { return "Sample"; }\n'
            'std::string_view GetShaderDefineName() override { return "SAMPLE"; }\n'
            'bool HasShaderDefine(RE::BSShader::Type type) override { return true; }\n'
            'uint EnableReflections = true;\n', encoding="utf-8")
        (headers / "Sample.cpp").write_text(
            'Options Sample::GetShaderDefineOptions()\n{\n'
            ' if (settings.EnableReflections) { result.push_back({ "REFLECTIONS", "" }); }\n'
            ' return result;\n}\n', encoding="utf-8")
        self.write_config(entries=[{"entry": "BloodSplatter:Pixel:1", "defines": []},
                                   {"entry": "Utility:Pixel:1", "defines": []}])
        output = self.root / "profile.yaml"
        builder.filter_profile_defines(self.config, output, set(), self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        self.assertEqual(entries[0]["defines"], ["REFLECTIONS", "SAMPLE"])
        self.assertEqual(entries[1]["defines"], [])
        original = output.read_bytes()
        builder.filter_profile_defines(output, output, set(), self.root)
        self.assertEqual(output.read_bytes(), original)
        builder.filter_profile_defines(output, output, {"SAMPLE"}, self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        self.assertEqual(entries[0]["defines"], [])
        header.write_text(header.read_text().replace("= true", "= false"), encoding="utf-8")
        builder.filter_profile_defines(self.config, output, set(), self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        self.assertEqual(entries[0]["defines"], ["SAMPLE"])
        self.write_extra_capture([{"kind": "engine", "runtime": "SE", "source": "BloodSplatter.hlsl",
                                   "shader": "BloodSplatter", "type": "BloodSplatter", "descriptor": 1,
                                   "stage": "Pixel", "key": "BloodSplatter:Pixel:SAMPLE ",
                                   "path": "BloodSplatter/1.pso"}])
        captured = builder.extra_shader_requests(self.root, "SE")["BloodSplatter/1.pso"]
        self.assertNotIn("REFLECTIONS", captured["key"])
        header.write_text(header.read_text().replace("= false", "= true"), encoding="utf-8")
        captured = builder.extra_shader_requests(self.root, "SE")["BloodSplatter/1.pso"]
        self.assertIn("REFLECTIONS ", captured["key"])
        self.assertIn(("REFLECTIONS", None), captured["defines"])

    def test_profile_enables_options_gated_on_runtime_readiness(self):
        import yaml

        headers = self.root / "src/Features"
        headers.mkdir(parents=True)
        (headers / "ExtendedMaterials.h").write_text(
            'std::string GetShortName() override { return "ExtendedMaterials"; }\n'
            'std::string_view GetShaderDefineName() override { return "EXTENDED_MATERIALS"; }\n'
            'bool HasShaderDefine(RE::BSShader::Type type) override { return type == RE::BSShader::Type::BloodSplatter; }\n',
            encoding="utf-8")
        (headers / "ExtendedMaterials.cpp").write_text(
            'Options ExtendedMaterials::GetShaderDefineOptions()\n{\n'
            ' if (TerrainReady())\n  options.emplace_back("EM_TERRAIN_VT", "");\n'
            ' return options;\n}\n', encoding="utf-8")
        self.write_config(entries=[{"entry": "BloodSplatter:Pixel:1", "defines": []},
                                   {"entry": "Utility:Pixel:1", "defines": ["LOD_LANDSCAPE"]},
                                   {"entry": "Utility:Pixel:2", "defines": []}])
        output = self.root / "profile.yaml"
        builder.filter_profile_defines(self.config, output, set(), self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        self.assertIn("EM_TERRAIN_VT", entries[0]["defines"])
        self.assertIn("EM_TERRAIN_VT", entries[1]["defines"])
        self.assertNotIn("EM_TERRAIN_VT", entries[2]["defines"])
        builder.filter_profile_defines(self.config, output, {"EXTENDED_MATERIALS"}, self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        self.assertTrue(all("EM_TERRAIN_VT" not in entry["defines"] for entry in entries))

    def test_profile_keeps_reverse_z_disabled_for_older_defaults(self):
        import yaml

        headers = self.root / "src/Features"
        headers.mkdir(parents=True)
        for setting in ("EnableReverseZ", "EnableReverseZBuffer"):
            with self.subTest(setting=setting):
                (headers / "ReverseZ.h").write_text(
                    'std::string GetShortName() override { return "ReverseZ"; }\n'
                    'std::string_view GetShaderDefineName() override { return "REVERSE_Z"; }\n'
                    f'bool {setting} = false;\n', encoding="utf-8")
                self.write_config(entries=[{"entry": "Lighting:Pixel:1", "defines": ["REVERSE_Z"]}])
                output = self.root / "profile.yaml"
                builder.filter_profile_defines(self.config, output, set(), self.root)
                entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
                self.assertEqual(entries[0]["defines"], [])

    def test_option_of_an_unsaved_member_is_discovered(self):
        headers = self.root / "src/Features"
        headers.mkdir(parents=True)
        (headers / "Sample.h").write_text(
            'std::string GetShortName() override { return "Sample"; }\n'
            'std::string_view GetShaderDefineName() override { return "SAMPLE"; }\n'
            'bool ShowDebug = false;\n', encoding="utf-8")
        (headers / "Sample.cpp").write_text(
            'Options Sample::GetShaderDefineOptions()\n{\n'
            ' if (ShowDebug) { result.push_back({ "SAMPLE_DEBUG", "" }); }\n'
            ' return result;\n}\n', encoding="utf-8")
        self.assertEqual(builder.default_feature_option_defines(self.root), ({}, {"SAMPLE_DEBUG"}))

    def test_profile_adds_global_and_multiple_type_declarations(self):
        import yaml

        headers = self.root / "src/Features"
        headers.mkdir(parents=True)
        declarations = (("Global", "true"), ("Snow", "type == RE::BSShader::Type::Lighting || "
                                           "type == RE::BSShader::Type::Grass || "
                                           "type == RE::BSShader::Type::DistantTree"))
        for short, expression in declarations:
            (headers / f"{short}.h").write_text(
                f'std::string GetShortName() override {{ return "{short}"; }}\n'
                f'std::string_view GetShaderDefineName() override {{ return "{short.upper()}"; }}\n'
                f'bool HasShaderDefine(RE::BSShader::Type type) override {{ return {expression}; }}\n',
                encoding="utf-8")
        families = ("Lighting", "Grass", "DistantTree", "BloodSplatter", "Utility")
        self.write_config(entries=[{"entry": f"{family}:Pixel:1", "defines": []} for family in families])
        output = self.root / "profile.yaml"
        builder.filter_profile_defines(self.config, output, set(), self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        self.assertEqual([entry["defines"] for entry in entries],
                         [["GLOBAL", "SNOW"], ["GLOBAL", "SNOW"], ["GLOBAL", "SNOW"], ["GLOBAL"], []])
        builder.filter_profile_defines(output, output, {"GLOBAL"}, self.root)
        entries = yaml.safe_load(output.read_text())["shaders"][0]["configs"]["PSHADER"]["entries"]
        self.assertEqual([entry["defines"] for entry in entries], [["SNOW"], ["SNOW"], ["SNOW"], [], []])

    def test_profiles_follow_current_shader_declarations_and_boot_defaults(self):
        import yaml

        declared = builder.static_feature_defines(ROOT)
        self.assertIn("EXTENDED_MATERIALS", declared["Grass"])
        reverse_z_default = "REVERSE_Z" in builder.default_reverse_z_defines(ROOT)
        for runtime, config in builder.CONFIGS.items():
            with self.subTest(runtime=runtime):
                strip, _, _ = builder.profile_strip_defines(ROOT, "aio", runtime)
                output = self.root / f"profile-{runtime}.yaml"
                builder.filter_profile_defines(config, output, strip)
                for shader in yaml.safe_load(output.read_text())["shaders"]:
                    for stage in shader["configs"].values():
                        for entry in stage["entries"]:
                            family = entry["entry"].split(":", 1)[0]
                            present = {define.split("=", 1)[0] for define in
                                       stage.get("common_defines", []) + entry.get("defines", [])}
                            self.assertFalse(strip & present, entry["entry"])
                            self.assertLessEqual(declared.get(family, set()) - strip, present, entry["entry"])
                            if family != "Utility":
                                self.assertLessEqual(declared.get("*", set()) - strip, present, entry["entry"])
                            self.assertEqual("REVERSE_Z" in present, reverse_z_default, entry["entry"])
                permutations = builder.cache_shader_permutations(output, runtime)
                self.assertTrue(permutations)
                for path, (_, key) in permutations.items():
                    self.assertEqual("REVERSE_Z " in key, reverse_z_default, path)

    def write_extra_capture(self, requests):
        (self.root / "features").mkdir(exist_ok=True)
        headers = self.root / "src/Features"
        headers.mkdir(parents=True, exist_ok=True)
        (headers / "ReverseZ.h").write_text(
            'std::string GetShortName() override { return "ReverseZ"; }\n'
            'std::string_view GetShaderDefineName() override { return "REVERSE_Z"; }\n'
            'bool EnableReverseZBuffer = true;\n', encoding="utf-8")
        path = self.root / ".github/configs/shader-cache-inputs.json"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps({"schemaVersion": 1, "runtime": "SE", "requests": requests}))

    def test_portable_standalone_key_matches_production_cpp_vector(self):
        defines = [["VR", ""], ["REVERSE_Z", ""], ["VR", ""]]
        self.assertEqual(builder.standalone_compile_key("Effects11/QuadVS.hlsl", "main", "vs_5_0", 34818, defines),
                         "95db091fa85c9a6fb12d3f348b3fdd5e")

    def test_physical_sky_boot_requests_are_in_both_release_caches(self):
        self.write_extra_capture([])
        catalog = Path("src/Features/PhysicalSky/ShaderPrograms.def")
        (self.root / catalog).parent.mkdir()
        (self.root / catalog).write_bytes((ROOT / catalog).read_bytes())
        for runtime in ("SE", "VR"):
            with self.subTest(runtime=runtime):
                requests = builder.extra_shader_requests(self.root, runtime)
                stages = {request["profile"] for request in requests.values()}
                self.assertEqual(stages, {"vs_5_0", "ps_5_0", "cs_5_0"})
                sweeps = [request for request in requests.values() if request["entryPoint"] == "sweepCloudAmbient"]
                self.assertEqual({dict(request["defines"]).get("CLOUD_AMBIENT_SWEEP_THREADS") for request in sweeps},
                                 {None, "16"})
                self.assertTrue(all(("VR" in dict(request["defines"])) == (runtime == "VR") for request in requests.values()))
                if runtime == "SE":
                    self.assertIn("PhysicalSky/CloudBoundary.hlsl.vertexMain.5848d88a40205e7a1c93680b272ea3ac.vso", requests)

    def test_release_cache_matches_standalone_keys_recorded_by_ae(self):
        requests = builder.extra_shader_requests(ROOT, "SE")
        for path in (
                "Utility.hlsl.main.05194eb1a057e8bf03d59c3b115b4b39.gso",
                "Utility.hlsl.main.4b44a2413fba45082160ffc0b62182a8.pso",
                "Utility.hlsl.main.8af94fdae6777eb464c89aabf609c26d.pso",
                "InteriorSun/WindowShadow.hlsl.FullscreenVS.87164d271ca72f78561d3a114a56a90a.vso",
                "ScreenSpaceGI/gi.cs.hlsl.main.f7ed237bbd5bebc87aa2b03747f59104.cso",
                "PhysicalSnow/PhysicalSnowShared.hlsl.PSMain.2157659d09f55f862e019ae96c9e4cbe.pso",
                "PhysicalSnow/PhysicalSnowTerminalCS.hlsl.TransferMain.99ce2b03fd7d465436c0c0ef84da03f8.cso",
                "ScreenSpacePhysicalParticles/Actors/ActorLookup.hlsl.CaptureGS.498f28ab775940763ca547d3935c3702.gso",
                "ScreenSpacePhysicalParticles/Core/ParticleSimulationCS.hlsl.RibbonMain.e9af768e62b78c490ec49a160b02e511.cso",
                "ScreenSpacePhysicalParticles/Fields/WindFieldUpdateCS.hlsl.Main.31c8ec19204b66df7d64225f04e66ad1.cso",
                "DeferredCompositeCS.hlsl.main.069c329cba789db21d6ec2286fa0e190.cso",
                "DeferredCompositeCS.hlsl.main.d099d26d637b0d18870799112ae009b4.cso",
                "LightLimitFix/ShadowDepthWarp.hlsl.main.bce8f621a0ec739f6f693063c7c38854.cso",
                "LightLimitFix/ShadowDepthWarp.hlsl.main.50cb34692b86f03e13663e579effc60f.pso",
                "PostProcessing/fullscreen.hlsli.FullscreenTriangleVS.37e145e9968eeaa18b7353f4433df46f.vso",
                "ViewAtmosphere/Composite.cs.hlsl.main.e03356bc74ca0b3066e79da3ea09d12f.cso"):
            self.assertIn(path, requests.keys())
        self.assertFalse(any(path.startswith(("VR/", "ReverseZ/", "VRStereoOptimizations/")) for path in requests))
        depth = [dict(r["defines"]) for r in requests.values() if r["source"] == "TerrainBlending/DepthBlend.hlsl"]
        self.assertEqual({"MERGE" in d for d in depth}, {False, True})

    def test_particle_shaders_are_cached_with_the_defines_the_game_uses(self):
        lighting = {"IBL", "SKYLIGHTING", "EXP_HEIGHT_FOG", "PHYSICAL_SKY", "VOLUMETRIC_SHADOWS", "TERRAIN_SHADOWS", "CLOUD_SHADOWS"}
        airborne, ribbon, splat = {"AIRBORNE_PASS"}, {"AIRBORNE_PASS", "RIBBON_PASS"}, {"SPLAT_PASS", "OWNED_SPLAT_STORAGE"}
        blood, leaves = "PhysicalBlood/PhysicalBloodShared.hlsl", "PhysicalLeaves/PhysicalLeavesShared.hlsl"
        expected = {
            (blood, "VSMain"): [lighting | {"EFFECTS11"} | variant for variant in (airborne, splat)],
            (blood, "RibbonVSMain"): [lighting | {"EFFECTS11"} | ribbon],
            (blood, "PSMain"): [lighting | {"EFFECTS11"} | variant for variant in (airborne, ribbon, splat)],
            (leaves, "VSMain"): [set()],
            (leaves, "PSMain"): [lighting],
            ("PhysicalSnow/PhysicalSnowShared.hlsl", "PSMain"): [lighting],
            ("ScreenSpacePhysicalParticles/Core/ParticleEmissionCS.hlsl", "EmitMain"): [{"SSPP_SNOW_TRANSPORT"}],
        }
        values = {"SSPP_SNOW_TRANSPORT": "1"}
        shared = {"WINPC", "DX11", "REVERSE_Z", "VR", "VSHADER", "PSHADER", "COMPUTESHADER"}
        for runtime in ("SE", "VR"):
            requests = builder.extra_shader_requests(ROOT, runtime).values()
            for (source, entry), variants in expected.items():
                with self.subTest(runtime=runtime, source=source, entry=entry):
                    found = [{name: value for name, value in r["defines"] if name not in shared}
                             for r in requests if (r["source"], r.get("entryPoint")) == (source, entry)]
                    self.assertCountEqual(found, [{name: values.get(name, "") for name in variant} for variant in variants])

    def test_rain_vertex_shaders_are_cached_with_sky_and_fog(self):
        for runtime in ("SE", "VR"):
            requests = builder.extra_shader_requests(ROOT, runtime).values()
            for source in ("Curtains", "DropSkyLight", "Layers"):
                with self.subTest(runtime=runtime, source=source):
                    self.assertTrue(any(r["source"] == f"RealRain/{source}.hlsl" and r["profile"] == "vs_5_0" and
                                        {"PHYSICAL_SKY", "EXP_HEIGHT_FOG"} <= set(dict(r["defines"])) for r in requests))

    def test_define_lists_built_at_run_time_are_declared(self):
        # The sweep cannot read these lists: undeclared, it caches a variant the game never asks for.
        config = json.loads((ROOT / ".github/configs/runtime-shader-variants.json").read_text(encoding="utf-8"))
        with patch.object(builder, "add_runtime_programs"):
            declared = {(r["source"], r["profile"], r["entryPoint"]) for runtime in ("SE", "VR")
                        for r in builder.extra_shader_requests(ROOT, runtime).values() if r["kind"] == "standalone"}
        declared |= {(shader, variant.get("profile") or validator.suffix_profile(shader), variant.get("entry", "main"))
                     for shader, variants in config["variants"].items() for variant in variants}
        missing = {job for job in validator.runtime_define_jobs(ROOT) - declared if job[0] not in config["skip"]}
        self.assertEqual(missing, set(), "add their release defines to default_standalone_requests in tools/build-shader-cache.py")

    def test_queued_shaders_are_read_from_the_source(self):
        self.write_extra_capture([])
        source = self.root / "src/Features/Example.inl"
        source.parent.mkdir(parents=True, exist_ok=True)
        path = 'L"Data\\\\Shaders\\\\Example\\\\{}.hlsl"'
        source.write_text("\n".join((
            f'set.Add<ID3D11GeometryShader>(slot->second, {path.format("Shape")}, {{ {{ "GSHADER", "1" }}, {{ "EXTRA", "" }} }}, "Main");',
            f'set->Add<ID3D11ComputeShader>(blurCS, {path.format("BlurCS")});',
            f'constexpr auto litPath = {path.format("Lit")};',
            'set.Add<ID3D11PixelShader>(litPS, litPath, std::move(defines), "PSMain");')), encoding="utf-8")
        calls, _ = validator.collect_calls(self.root)
        self.assertEqual(calls, {
            ("Example/Shape.hlsl", "gs_5_0", "Main"): {("GSHADER=1", "EXTRA")},
            ("Example/BlurCS.hlsl", "cs_5_0", "main"): {()},
            ("Example/Lit.hlsl", "ps_5_0", "PSMain"): {()}})
        self.assertEqual(validator.runtime_define_jobs(self.root), {("Example/Lit.hlsl", "ps_5_0", "PSMain")})
        source.write_text(f'set.Add<ID3D11PixelShader>(shader, {path.format("Lit")}, {{ {{ "SIZE", size }} }}, "PSMain");', encoding="utf-8")
        self.assertEqual(validator.runtime_define_jobs(self.root), {("Example/Lit.hlsl", "ps_5_0", "PSMain")})
        for call in ("set.Add<ID3D11PixelShader>(shader, path);",
                     f'set.Add<ID3D11PixelShader>(shader, {path.format("Lit")}, {{}}, entry);',
                     f'set.Add<ID3D11PixelShader>(shader, {path.format("Lit")}, wet ? a : b, "PSMain");',
                     r'set.Add<ID3D11PixelShader>(shader, LR"(Data\Shaders\Example\Lit.hlsl)");'):
            with self.subTest(call=call), self.assertRaisesRegex(ValueError, "literal or constexpr"):
                source.write_text(call, encoding="utf-8")
                validator.collect_calls(self.root)

    def test_vr_startup_and_paraboloid_shaders_survive_packaging(self):
        requests = builder.extra_shader_requests(ROOT, "VR")
        blend = [dict(r["defines"]) for r in requests.values() if r["source"] == "VR/StereoBlendCS.hlsl"]
        self.assertEqual(len(blend), 4)
        self.assertTrue(all(d["FRAMEBUFFER"] == "" and d["VR"] == "" for d in blend))
        self.assertTrue(any(r["source"] == "VR/DynamicNearClipCS.hlsl" for r in requests.values()))
        stencil = [dict(r["defines"]) for r in requests.values() if r["source"] == "VRStereoOptimizations/StencilCS.hlsl"]
        self.assertEqual(len(stencil), 3)
        self.assertTrue(all(d["FRAMEBUFFER"] is None for d in stencil))
        reproject = [dict(r["defines"]) for r in requests.values() if r["source"] == "ScreenSpaceGI/reproject.cs.hlsl"]
        default = [d for d in reproject if "GI" not in d and "HALF_RES" in d and "TEMPORAL_DENOISER" in d]
        self.assertEqual({"DEBUG_DISOCCLUSION" in d for d in default}, {True, False})
        self.assertTrue(all("FRAMEBUFFER" in d for d in reproject))
        self.assertEqual({r["source"] for r in requests.values() if r["source"].startswith("ReverseZ/")}, {
            "ReverseZ/HiddenAreaMeshVS.hlsl", "ReverseZ/OccluderBoxVS.hlsl", "ReverseZ/OccluderDepthDownscalePS.hlsl"})
        geometry = [path for path in requests if path.startswith("Utility.hlsl.") and path.endswith(".gso")]
        self.assertEqual(len(geometry), 32)
        blob = self.cache / geometry[0]
        blob.write_bytes(b"DXBC")
        builder.prune_non_cache_files(self.cache)
        self.assertTrue(blob.is_file())

    def test_compute_stage_define_follows_the_selected_sources(self):
        self.assertEqual(builder.compute_stage_define(self.root), "COMPUTESHADER")
        (self.root / "src").mkdir()
        cache = self.root / "src/ShaderCache.cpp"
        cache.write_text('defines[0] = { "CSHADER", nullptr };', encoding="utf-8")
        self.assertEqual(builder.compute_stage_define(self.root), "CSHADER")
        cache.write_text('defines[0] = { "COMPUTESHADER", nullptr };', encoding="utf-8")
        self.assertEqual(builder.compute_stage_define(self.root), "COMPUTESHADER")

    def test_captured_standalone_macros_target_each_runtime(self):
        self.write_extra_capture([{"kind": "standalone", "source": "Feature/Main.hlsl", "runtime": "SE",
                                   "entryPoint": "main", "profile": "cs_5_0", "flags": 34818,
                                   "defines": [["COMPUTESHADER", ""], ["WINPC", ""], ["DX11", ""], ["REVERSE_Z", ""]]}])
        se = builder.extra_shader_requests(self.root, "SE")
        vr = builder.extra_shader_requests(self.root, "VR")
        self.assertEqual(len(se), 1)
        self.assertEqual(len(vr), 1)
        se_request, vr_request = next(iter(se.values())), next(iter(vr.values()))
        self.assertNotIn("VR", dict(se_request["defines"]))
        self.assertEqual(dict(vr_request["defines"])["VR"], "")
        self.assertNotEqual(se_request["key"], vr_request["key"])
        self.assertTrue(next(iter(se)).startswith("Feature/Main.hlsl.main."))
        self.assertTrue(next(iter(se)).endswith(".cso"))

    def test_shadow_variants_cover_sample_multipliers_and_both_vr_eyes(self):
        self.write_extra_capture([{"kind": "standalone", "source": "ScreenSpaceShadows/RaymarchCS.hlsl",
                                   "runtime": "SE", "entryPoint": "main", "profile": "cs_5_0", "flags": 34818,
                                   "defines": [["COMPUTESHADER", ""], ["SAMPLE_COUNT", "80"]]}])
        se = builder.extra_shader_requests(self.root, "SE")
        self.assertLessEqual({"64", "80", "120", "960"}, {dict(r["defines"])["SAMPLE_COUNT"] for r in se.values()})
        vr = list(builder.extra_shader_requests(self.root, "VR").values())
        for right in (False, True):
            counts = {dict(r["defines"])["SAMPLE_COUNT"] for r in vr if ("RIGHT" in dict(r["defines"])) == right}
            self.assertEqual(counts, {"64", "128", "192", "256"})

    def test_captured_engine_alias_uses_runtime_descriptor(self):
        self.write_extra_capture([{"kind": "engine", "runtime": "SE", "source": "ISLensFlareVisibility.hlsl",
                                   "shader": "LensFlareVisibility", "type": "ImageSpace", "descriptor": 101,
                                   "stage": "Pixel", "key": "LensFlareVisibility:Pixel:REVERSE_Z ",
                                   "path": "LensFlareVisibility/65.pso"}])
        request = builder.extra_shader_requests(self.root, "VR")["LensFlareVisibility/68.pso"]
        self.assertEqual(request["key"], "LensFlareVisibility:Pixel:REVERSE_Z ")
        self.assertIn(("VR", None), request["defines"])

    def test_sss_cache_covers_both_prepasses_and_all_blur_directions(self):
        self.write_extra_capture([])
        shaders = self.root / "features/SSS/Shaders/SubsurfaceScattering"
        shaders.mkdir(parents=True)
        for source in ("DiffuseExtractionCS.hlsl", "SeparableSSSCS.hlsl"):
            (shaders / source).write_text("", encoding="utf-8")
        self.assertFalse(builder.extra_shader_requests(self.root, "SE"))
        (self.root / "features/SSS/CORE").touch()
        for runtime in ("SE", "VR"):
            requests = list(builder.extra_shader_requests(self.root, runtime).values())
            prepasses = [dict(r["defines"]) for r in requests if "DiffuseExtractionCS" in r["source"]]
            blurs = [dict(r["defines"]) for r in requests if "SeparableSSSCS" in r["source"]]
            self.assertEqual(sorted("BURLEY" in d for d in prepasses), [False, True])
            self.assertEqual(sorted(("BURLEY" in d, "HORIZONTAL" in d) for d in blurs),
                             [(False, False), (False, True), (True, False)])

    def test_captured_reverse_z_variants_follow_disabled_boot_default(self):
        self.write_extra_capture([{"kind": "engine", "runtime": "SE", "source": "Lighting.hlsl",
                                   "shader": "Lighting", "type": "Lighting", "descriptor": 1,
                                   "stage": "Pixel", "key": "Lighting:Pixel:REVERSE_Z ", "path": "Lighting/1.pso"},
                                  {"kind": "standalone", "source": "Main.hlsl", "runtime": "SE",
                                   "entryPoint": "main", "profile": "cs_5_0", "flags": 34818,
                                   "defines": [["COMPUTESHADER", ""], ["REVERSE_Z", ""]]}])
        header = self.root / "src/Features/ReverseZ.h"
        header.write_text(header.read_text().replace("= true;", "= false;"))
        requests = builder.extra_shader_requests(self.root, "SE")
        self.assertEqual(requests["Lighting/1.pso"]["key"], "Lighting:Pixel:")
        self.assertTrue(all("REVERSE_Z" not in dict(request["defines"]) for request in requests.values()))

    def test_captured_descriptors_can_share_identical_disk_bytecode(self):
        request = {"kind": "engine", "runtime": "SE", "source": "RunGrass.hlsl",
                   "shader": "RunGrass", "type": "Grass", "descriptor": 8, "stage": "Pixel",
                   "key": "RunGrass:Pixel:RENDER_DEPTH REVERSE_Z ", "path": "RunGrass/8.pso"}
        self.write_extra_capture([request, {**request, "descriptor": 9}])
        self.assertEqual(len(builder.extra_shader_requests(self.root, "SE")), 1)

    def test_captured_cache_rejects_unsafe_sources_and_nonrelease_flags(self):
        request = {"kind": "standalone", "runtime": "SE", "source": "../outside.hlsl", "entryPoint": "main",
                   "profile": "cs_5_0", "flags": 34818, "defines": []}
        self.write_extra_capture([request])
        with self.assertRaisesRegex(ValueError, "Unsafe captured shader source"):
            builder.extra_shader_requests(self.root, "SE")
        self.write_extra_capture([{**request, "source": "Main.hlsl", "flags": 1}])
        with self.assertRaisesRegex(ValueError, "default release"):
            builder.extra_shader_requests(self.root, "SE")

    def test_live_capture_normalizes_debug_flags_for_release(self):
        self.write_config()
        record = {"kind": "standalone", "runtime": "SE", "source": "Main.hlsl", "entryPoint": "main",
                  "profile": "cs_5_0", "flags": 3,
                  "defines": [["COMPUTESHADER", ""], ["D3DCOMPILE_DEBUG", ""], ["D3DCOMPILE_SKIP_OPTIMIZATION", ""]]}
        log = self.root / "capture.log"
        log.write_text("[D] ShaderCacheInput " + json.dumps(record))
        output = self.root / "capture.json"
        with patch.object(builder, "CONFIGS", {"SE": self.config}):
            builder.capture_shader_inputs(log, output)
        captured = json.loads(output.read_text())["requests"][0]
        self.assertEqual(captured["flags"], builder.DEFAULT_STANDALONE_FLAGS)
        self.assertEqual(captured["defines"], [["COMPUTESHADER", ""]])

    def test_supplementary_compiler_preserves_empty_macro_values(self):
        self.write_extra_capture([{"kind": "standalone", "runtime": "SE", "source": "Main.hlsl",
                                   "entryPoint": "main", "profile": "cs_5_0", "flags": 34818,
                                   "defines": [["EMPTY", ""]]}])
        with patch.object(builder, "REPO", self.root), patch.object(builder.subprocess, "run",
                return_value=Mock(returncode=0, stdout="", stderr="")) as compile_shader:
            builder.compile_extra_shaders(self.cache, self.shaders, "SE", "fxc.exe", 1)
        self.assertIn("/DEMPTY= ", compile_shader.call_args.args[0])

    def test_supplementary_compile_times_use_runtime_identities(self):
        output = self.root / "timings.json"
        request = {"source": "Main.hlsl", "entryPoint": "main", "profile": "ps_5_0", "defines": []}
        requests = {"RunGrass/1A.pso": dict(request, kind="engine", type="Grass", stage="Pixel"),
                    "Lighting/1.pso": dict(request, kind="engine", type="Lighting", stage="Pixel"),
                    "Main.hlsl.main.abc.pso": dict(request, kind="standalone")}
        with patch.object(builder, "extra_shader_requests", return_value=requests), \
                patch.object(builder.subprocess, "run", return_value=Mock(returncode=0, stdout="", stderr="")), \
                patch.object(builder.time, "perf_counter", side_effect=[0, 1.25, 1.5, 2, 2.5, 3]):
            builder.compile_extra_shaders(self.cache, self.shaders, "SE", "fxc.exe", 1, extra_timings=output)
        self.assertEqual(json.loads(output.read_text()),
                         {"Grass:Pixel:1A": 1250, "Lighting:Pixel:1": 500, "Main.hlsl.main.abc.pso": 500})

    def test_identical_supplementary_compiles_run_once(self):
        request = {"kind": "standalone", "source": "Main.hlsl", "entryPoint": "main", "profile": "cs_5_0", "defines": []}
        requests = {"a.cso": request, "b.cso": dict(request, defines=[["UNUSED", ""]]),
                    "used.cso": dict(request, defines=[["USED", ""]]), "entry.cso": dict(request, entryPoint="other")}
        fxc = FakeFxc(preprocess=lambda command: "used" if "/DUSED= " in command else "plain",
                      blob=lambda command: Path(command[command.index("/Fo") + 1]).name.encode())
        with patch.object(builder, "extra_shader_requests", return_value=requests), \
                patch.object(builder.subprocess, "run", side_effect=fxc):
            builder.compile_extra_shaders(self.cache, self.shaders, "SE", "fxc.exe", 1)
        self.assertEqual({name: (self.cache / name).read_bytes() for name in requests},
                         {"a.cso": b"a.cso", "b.cso": b"a.cso", "used.cso": b"used.cso", "entry.cso": b"entry.cso"})

    def test_duplicate_timings_follow_what_the_runtime_shares(self):
        standalone = {"kind": "standalone", "source": "Main.hlsl", "entryPoint": "main", "profile": "ps_5_0", "defines": []}
        engine = dict(standalone, kind="engine", type="Grass", stage="Pixel")
        requests = {"a.pso": standalone, "Grass/1.pso": engine, "b.pso": standalone, "Grass/2.pso": engine}
        output = self.root / "timings.json"
        with patch.object(builder, "extra_shader_requests", return_value=requests), \
                patch.object(builder.subprocess, "run", side_effect=FakeFxc()), \
                patch.object(builder.time, "perf_counter", side_effect=[0, 2]):
            builder.compile_extra_shaders(self.cache, self.shaders, "SE", "fxc.exe", 1, extra_timings=output)
        self.assertEqual(json.loads(output.read_text()),
                         {"a.pso": 2000, "b.pso": 2000, "Grass:Pixel:1": 2000, "Grass:Pixel:2": 0})

    def test_unpreprocessable_compiles_are_never_merged(self):
        commands = [["fxc.exe", "/T", "cs_5_0", "/Fo", name, "Main.hlsl"] for name in ("a", "b")]
        with patch.object(builder.subprocess, "run", return_value=Mock(returncode=1, stdout="", stderr="")):
            self.assertEqual(builder.group_identical_compiles(commands, 1), [[0], [1]])

    def test_grouping_without_hlslkit_compiles_everything(self):
        with patch.dict(sys.modules, {"hlslkit": None}):
            self.assertEqual(builder.group_identical_compiles([["fxc.exe", "Main.hlsl"]] * 2, 1), [[0], [1]])

    def test_supplementary_skipped_stages_compile_like_the_runtime(self):
        requests = {"Lighting/1.pso": {"kind": "engine", "type": "Lighting", "stage": "Pixel", "source": "Lighting.hlsl",
                                       "entryPoint": "main", "profile": "ps_5_0", "defines": [["PSHADER", None]]}}
        fxc = FakeFxc()
        with patch.object(builder, "extra_shader_requests", return_value=requests), \
                patch.object(builder.subprocess, "run", side_effect=fxc):
            builder.compile_extra_shaders(self.cache, self.shaders, "SE", "fxc.exe", 1)
        self.assertIn("/Od", fxc.commands[0])
        self.assertNotIn("/Ges", fxc.commands[0])

    def test_supplementary_compiler_rejects_unsuppressed_warnings(self):
        for source, warning, returncode, accepted in (
                ("LightLimitFix/ClusterCullingCS.hlsl", "X4714", 0, False),
                ("Other/ClusterCullingCS.hlsl", "X4714", 0, False),
                ("ExponentialHeightFog/VolumetricFogLightScatteringCS.hlsl", "X4714", 0, True),
                ("ExponentialHeightFog/VolumetricFogLightScatteringCS.hlsl", "X3206", 0, False),
                ("LightLimitFix/ClusterCullingCS.hlsl", "X3206", 0, False),
                ("SnowDeformation/SnowDeformationUpdateCS.hlsl", "X4000", 0, False),
                ("ScreenSpacePhysicalParticles/Fields/WindFieldUpdateCS.hlsl", "X4000", 0, False),
                ("ViewAtmosphere/LightScattering.cs.hlsl", "X3571", 0, True),
                ("ViewAtmosphere/LightScattering.cs.hlsl", "X4000", 0, False),
                ("Main.hlsl", "X1519", 0, True),
                ("LightLimitFix/ClusterCullingCS.hlsl", "X1519", 1, False)):
            with self.subTest(source=source, warning=warning, returncode=returncode):
                self.write_extra_capture([{"kind": "standalone", "runtime": "SE", "source": source,
                                           "entryPoint": "main", "profile": "cs_5_0", "flags": 34818,
                                           "defines": []}])
                diagnostics = f"warning {warning}: compiler diagnostic\n"
                with patch.object(builder, "REPO", self.root), patch.object(builder.subprocess, "run",
                        return_value=Mock(returncode=returncode, stdout="", stderr=diagnostics)):
                    if accepted:
                        builder.compile_extra_shaders(self.cache, self.shaders, "SE", "fxc.exe", 1)
                    else:
                        with self.assertRaisesRegex(ValueError, warning):
                            builder.compile_extra_shaders(self.cache, self.shaders, "SE", "fxc.exe", 1)

    def test_skip_optimization_matches_the_runtime_policy(self):
        self.assertTrue(builder.skips_optimization("Effect/40153.pso"))
        self.assertTrue(builder.skips_optimization("Lighting/11001B.pso"))
        self.assertFalse(builder.skips_optimization("Effect/40153.vso"))
        self.assertFalse(builder.skips_optimization("Lighting/11001B.vso"))
        self.assertFalse(builder.skips_optimization("Water/1.pso"))
        self.assertFalse(builder.skips_optimization("Particle/1.pso"))

    def test_skip_optimization_arguments_name_the_od_stages_and_policy(self):
        self.assertEqual(builder.skip_optimization_arguments(), [
            "--skip-optimization", "Effect.hlsl:PSHADER,Lighting.hlsl:PSHADER",
            "--skip-optimization-suppress-warnings", "X1519,X4000",
        ])

    def test_filter_skipped_stages_keeps_only_od_permutations(self):
        import yaml

        stage = {"common_defines": [], "entries": [{"entry": "x", "defines": []}]}
        cfg = {
            "common_defines": ["VR"],
            "shaders": [
                {"file": "Lighting.hlsl", "configs": {"PSHADER": stage, "VSHADER": stage}},
                {"file": "Effect.hlsl", "configs": {"PSHADER": stage}},
                {"file": "Water.hlsl", "configs": {"PSHADER": stage}},
            ],
        }
        with tempfile.TemporaryDirectory() as tmp:
            source, out = Path(tmp) / "in.yaml", Path(tmp) / "out.yaml"
            source.write_text(yaml.safe_dump(cfg), encoding="utf-8")
            builder.filter_skipped_stages(source, out)
            result = yaml.safe_load(out.read_text(encoding="utf-8"))
        self.assertEqual(result["common_defines"], ["VR"])
        self.assertEqual([(s["file"], sorted(s["configs"])) for s in result["shaders"]],
                         [("Lighting.hlsl", ["PSHADER"]), ("Effect.hlsl", ["PSHADER"])])

    def test_digest_strings_match_the_runtime_policy(self):
        """These are the exact strings ShaderCache.cpp's GetGlobalDefinesDigest hashes."""
        from hlslkit.shader_digest import to_hex

        self.assertEqual(builder.SKIPPED_OPTIMIZATION_TAG, "opt=skip;")
        # Pinned against Util::ShaderCompileFlags::DigestTag and the runtime tag concatenation;
        # a mismatch silently turns every shipped blob into a cache miss.
        self.assertEqual(to_hex(builder.global_digest_table("SE")[True]), "56e1e8e26b0184417e75e2676b5c7d76")
        self.assertEqual(to_hex(builder.global_digest_table("VR")[True]), "1512fbe36be1b3e56a3e4c7afa2c506e")

    def test_optimized_permutations_keep_the_shipped_digest(self):
        from hlslkit.shader_digest import to_hex

        # An empty optimized tag is what keeps the shipped cache reusable: the runtime folds
        # DigestTag(false) into GetGlobalDefinesDigest, so it must reduce to the untagged runtime
        # digest the builder has always shipped. Any non-empty tag would invalidate every
        # unaffected permutation on the next boot.
        self.assertEqual(to_hex(builder.global_digest_table("SE")[False]), "99aa06d3014798d86001c324468d497f")
        self.assertEqual(to_hex(builder.global_digest_table("VR")[False]), "6fb35f1393d16f1d7d6651d60a4129e2")

    def seed_skip_set_blobs(self, entries=("Effect:Pixel:0",)):
        """Pre-create the blobs the earlier passes would have produced, so the /Od pass has targets."""
        for entry in entries:
            source, hexid = entry.split(":")[0], entry.rsplit(":", 1)[1]
            blob = self.cache / source / (hexid + ".pso")
            blob.parent.mkdir(parents=True, exist_ok=True)
            blob.write_bytes(FakeFxc.BLOB)

    def test_record_compile_inputs_only_records(self):
        """Recording is the hashing step; the /Od pass is a separate mode that runs before it."""
        import yaml

        (self.cache / "CompileConfig.yaml").write_text(yaml.safe_dump({"shaders": [
            {"file": "Effect.hlsl", "configs": {"PSHADER": {
                "common_defines": ["PSHADER"], "entries": [{"entry": "Effect:Pixel:0", "defines": ["A"]}]}}},
        ]}), encoding="utf-8")
        self.seed_skip_set_blobs()
        with patch.object(builder, "REPO", self.root),                 patch.object(builder, "compile_unoptimized_permutations") as recompile,                 patch.object(builder, "shader_cache_manifest_entries", return_value={"Effect/0.pso": "d"}):
            builder.record_compile_inputs(self.cache, self.shaders, "SE")
        recompile.assert_not_called()

    def test_unoptimized_pass_runs_before_the_inputs_are_recorded(self):
        """Finalize re-checks the recorded bytecode, so the /Od pass must precede recording."""
        workflow = Path(".github/workflows/_shared-build.yaml").read_text(encoding="utf-8")
        self.assertNotIn("--fxc", workflow.split("--record-compile")[1].splitlines()[0])
        recompile = workflow.index("--recompile-unoptimized build/ShaderCache")
        record = workflow.index("--record-compile build/ShaderCache")
        finalize = workflow.index("--finalize-existing build/ShaderCache")
        self.assertLess(recompile, record)
        self.assertLess(record, finalize)


    def test_recompile_unoptimized_mode_requires_fxc_and_a_single_runtime(self):
        for argv, message in (
            (["--recompile-unoptimized", str(self.cache), "--shader-dir", str(self.shaders), "--runtime", "SE"],
             "--recompile-unoptimized requires --shader-dir, --fxc and a single --runtime"),
            (["--recompile-unoptimized", str(self.cache), "--shader-dir", str(self.shaders), "--fxc", "fxc.exe", "--runtime", "both"],
             "--recompile-unoptimized requires --shader-dir, --fxc and a single --runtime"),
        ):
            with self.subTest(argv=argv), patch.object(sys, "argv", ["build-shader-cache.py", *argv]),                     self.assertRaisesRegex(SystemExit, message):
                builder.main()

    def test_recompile_unoptimized_mode_runs_the_pass(self):
        self.seed_skip_set_blobs()
        (self.cache / "CompileConfig.yaml").write_text("shaders: []\n", encoding="utf-8")
        argv = ["build-shader-cache.py", "--recompile-unoptimized", str(self.cache), "--shader-dir",
                str(self.shaders), "--fxc", "fxc.exe", "--runtime", "SE", "--jobs", "3"]
        with patch.object(builder, "compile_unoptimized_permutations") as recompile,                 patch.object(sys, "argv", argv):
            builder.main()
        self.assertEqual(recompile.call_args.args[:3], (self.cache, self.shaders, "SE"))
        self.assertEqual(recompile.call_args.args[3:], ("fxc.exe", 3))

    def test_unoptimized_pass_accepts_only_optimizer_dependent_warnings(self):
        import yaml

        (self.cache / "CompileConfig.yaml").write_text(yaml.safe_dump({"shaders": [
            {"file": "Effect.hlsl", "configs": {"PSHADER": {
                "common_defines": ["PSHADER"], "entries": [{"entry": "Effect:Pixel:0", "defines": ["A"]}]}}},
            {"file": "Effect.hlsl", "configs": {"VSHADER": {
                "common_defines": ["VSHADER"], "entries": [{"entry": "Effect:Vertex:0", "defines": ["A"]}]}}},
        ]}), encoding="utf-8")
        self.seed_skip_set_blobs()
        self.assertEqual(builder._UNOPTIMIZED_ACCEPTED_WARNINGS, {"X1519", "X4000"})
        for warning, accepted in (("X4000", True), ("X1519", True), ("X3206", False), ("X3557", False)):
            with self.subTest(warning=warning):
                diagnostics = "warning " + warning + ": optimizer-dependent diagnostic\n"
                with patch.object(builder.subprocess, "run", side_effect=FakeFxc(stderr=diagnostics)) as compile_one:
                    if accepted:
                        builder.compile_unoptimized_permutations(self.cache, self.shaders, "SE", "fxc.exe", 1)
                    else:
                        with self.assertRaisesRegex(ValueError, warning):
                            builder.compile_unoptimized_permutations(self.cache, self.shaders, "SE", "fxc.exe", 1)
                # Only the Effect pixel permutation is checked; the vertex one stays /O3.
                self.assertEqual(len(compile_one.call_args_list), 1)
                self.assertIn("/Od", compile_one.call_args.args[0])

    def test_unoptimized_pass_takes_the_config_it_is_given(self):
        import yaml

        self.config.write_text(yaml.safe_dump({"shaders": [
            {"file": "Effect.hlsl", "configs": {"PSHADER": {
                "common_defines": ["PSHADER"], "entries": [{"entry": "Effect:Pixel:0", "defines": ["A"]}]}}},
        ]}), encoding="utf-8")
        self.seed_skip_set_blobs()
        # prune_non_cache_files() deletes the sidecar before this pass runs in the build path.
        self.assertFalse((self.cache / "CompileConfig.yaml").exists())
        with patch.object(builder.subprocess, "run", side_effect=FakeFxc()) as compile_one:
            builder.compile_unoptimized_permutations(self.cache, self.shaders, "SE", "fxc.exe", 1, self.config)
        self.assertEqual(len(compile_one.call_args_list), 1)

    def test_unoptimized_pass_rejects_a_blob_the_runtime_would_not_produce(self):
        self.write_config(source="Effect.hlsl", entries=[{"entry": "Effect:Pixel:0", "defines": ["A"]}])
        self.seed_skip_set_blobs()
        (self.cache / "Effect/0.pso").write_bytes(b"built with /O3")
        with patch.object(builder.subprocess, "run", side_effect=FakeFxc()), \
                self.assertRaisesRegex(ValueError, "does not match the runtime's /Od compile"):
            builder.compile_unoptimized_permutations(self.cache, self.shaders, "SE", "fxc.exe", 1, self.config)

    def test_unoptimized_pass_includes_supplementary_engine_permutations(self):
        import yaml

        self.config.write_text(yaml.safe_dump({"shaders": [
            {"file": "Lighting.hlsl", "configs": {"PSHADER": {
                "common_defines": ["PSHADER"], "entries": [{"entry": "Lighting:Pixel:1", "defines": ["B"]}]}}},
        ]}), encoding="utf-8")
        self.seed_skip_set_blobs(entries=("Lighting:Pixel:1",))
        engine = lambda source, stage, profile: {"kind": "engine", "stage": stage, "source": source,
                                                "defines": [["PSHADER", None]], "profile": profile}
        supplementary = {
            "Lighting/40000001.pso": engine("Lighting.hlsl", "Pixel", "ps_5_0"),
            "Lighting/41000001.vso": engine("Lighting.hlsl", "Vertex", "vs_5_0"),
            "Effect.hlsl.main.0123456789abcdef0123456789abcdef.pso": {
                "kind": "standalone", "stage": "Pixel", "source": "Effect.hlsl",
                "defines": [["PSHADER", None]], "profile": "ps_5_0"},
        }
        for relative in ("Lighting/40000001.pso", "Lighting/41000001.vso"):
            blob = self.cache / relative
            blob.parent.mkdir(parents=True, exist_ok=True)
            blob.write_bytes(FakeFxc.BLOB)
        fxc = FakeFxc()
        with patch.object(builder, "extra_shader_requests", return_value=supplementary), \
                patch.object(builder.subprocess, "run", side_effect=fxc):
            builder.compile_unoptimized_permutations(self.cache, self.shaders, "SE", "fxc.exe", 1, self.config)
        # Both captured and configured pixel permutations need shadow-only and illumination variants.
        self.assertEqual(sorted(path.name for path in (self.cache / "Lighting").iterdir()),
                         ["1-NativeLLF-Od.pso", "1-NativeLLF-RTGI-Od.pso", "1.pso",
                          "40000001-NativeLLF-Od.pso", "40000001-NativeLLF-RTGI-Od.pso", "40000001.pso", "41000001.vso"])
        self.assertEqual(len(fxc.commands), 6)
        for command in fxc.commands:
            destination = Path(command[command.index("/Fo") + 1])
            self.assertIn("/Od", command)
            self.assertEqual("/DRAYTRACED_ILLUMINATION=1" in command, destination.stem.endswith("-NativeLLF-RTGI-Od"))
            if destination.stem.endswith(("-NativeLLF-Od", "-NativeLLF-RTGI-Od")):
                self.assertIn("/DNATIVE_LLF=1", command)
                self.assertIn("/DLIGHT_LIMIT_FIX", command)
            else:
                self.assertNotIn("/DNATIVE_LLF=1", command)

    def test_shore_wave_vertex_has_an_optimized_illumination_only_cache_entry(self):
        self.write_config(stage="VSHADER", common=["VSHADER", "DYNAMIC_CUBEMAPS", "LIGHT_LIMIT_FIX"], entries=[
            {"entry": "Lighting:Vertex:1000003", "defines": ["ENVMAP", "SKINNED", "VC"]},
            {"entry": "Lighting:Vertex:100000B", "defines": ["ENVMAP", "SKINNED", "VC", "TRUE_PBR"]},
            {"entry": "Lighting:Vertex:1000002", "defines": ["ENVMAP", "SKINNED"]},
            {"entry": "Lighting:Vertex:3", "defines": ["SKINNED", "VC"]}])
        target = "Lighting/1000003-NativeLLF-RTGI.vso"
        fxc = FakeFxc()
        with patch.object(builder, "extra_shader_requests", return_value={}), \
                patch.object(builder.subprocess, "run", side_effect=fxc):
            flat = builder.release_shader_permutations(self.config, "SE", ROOT)
            vr = builder.release_shader_permutations(self.config, "VR", ROOT)
            builder.compile_extra_shaders(self.cache, self.shaders, "SE", "fxc.exe", 1, config=self.config)
        self.assertEqual(flat.keys() - vr.keys(), {target})
        self.assertNotIn("RAYTRACED_ILLUMINATION", flat["Lighting/1000003.vso"][1])
        self.assertEqual(flat[target][1], "Lighting:Vertex:ENVMAP LIGHT_LIMIT_FIX RAYTRACED_ILLUMINATION=1 SKINNED VC ")
        self.assertEqual(fxc.compiled, [self.cache / target])
        self.assertIn("/O3", fxc.commands[0])
        self.assertIn("/DRAYTRACED_ILLUMINATION=1", fxc.commands[0])
        self.assertNotIn("/DNATIVE_LLF=1", fxc.commands[0])
        self.assertNotIn("/DDYNAMIC_CUBEMAPS", fxc.commands[0])

    def test_effect_flame_vertices_have_optimized_illumination_entries_on_flat_only(self):
        source = "Effect.hlsl"
        vertices = {
            "Effect/43.vso": (source, "Effect:Vertex:TEXCOORD TEXTURE VC "),
            "Effect/14C7.vso": (source, "Effect:Vertex:ADDBLEND INDEXED_TEXTURE PARTICLES TEXCOORD TEXCOORD_INDEX TEXTURE VC "),
            "Effect/42.vso": (source, "Effect:Vertex:TEXCOORD TEXTURE "),
            "Effect/3.vso": (source, "Effect:Vertex:TEXCOORD VC "),
        }
        targets = {"Effect/43-NativeLLF-RTGI.vso", "Effect/14C7-NativeLLF-RTGI.vso"}
        self.config.touch()
        fxc = FakeFxc()
        with patch.object(builder, "cache_shader_permutations", side_effect=lambda *_: vertices.copy()), \
                patch.object(builder, "extra_shader_requests", return_value={}), \
                patch.object(builder.subprocess, "run", side_effect=fxc):
            flat = builder.release_shader_permutations(self.config, "SE", ROOT)
            vr = builder.release_shader_permutations(self.config, "VR", ROOT)
            builder.compile_extra_shaders(self.cache, self.shaders, "SE", "fxc.exe", 1, config=self.config)
        self.assertEqual(vr, vertices)
        self.assertEqual(flat.keys() - vr.keys(), targets)
        self.assertEqual(flat["Effect/43.vso"], vertices["Effect/43.vso"])
        self.assertEqual(flat["Effect/43-NativeLLF-RTGI.vso"],
                         (source, "Effect:Vertex:LIGHT_LIMIT_FIX RAYTRACED_ILLUMINATION=1 TEXCOORD TEXTURE VC "))
        self.assertEqual(set(fxc.compiled), {self.cache / target for target in targets})
        for command in fxc.commands:
            self.assertIn("/O3", command)
            self.assertIn("/DVSHADER", command)
            self.assertIn("/DRAYTRACED_ILLUMINATION=1", command)
            self.assertNotIn("/DNATIVE_LLF=1", command)

    def test_incompatible_effect_vertices_keep_their_shared_cache_entry(self):
        for define in ("SKINNED", "MSN_SPU_SKINNED", "STRIP_PARTICLES", "MEMBRANE", "BLOOD", "LIGHTING",
                       "PROJECTED_UV", "MULTBLEND", "MULTBLEND_DECAL", "SKY_OBJECT", "MOTIONVECTORS_NORMALS"):
            with self.subTest(define=define):
                vertex = ("Effect.hlsl", f"Effect:Vertex:TEXCOORD TEXTURE VC {define} ")
                self.assertEqual(builder.illumination_vertex_requests({"Effect/43.vso": vertex}), {})

    def test_unoptimized_command_drops_release_stripped_defines(self):
        command = builder._fxc_command("fxc.exe", "PSHADER", {"source": "Effect.hlsl", "defines": [
            "PSHADER", "A", "D3DCOMPILE_DEBUG", "D3DCOMPILE_SKIP_OPTIMIZATION", "DEBUG"]}, self.root / "out.pso", [])
        # The /O3 pass compiles with these stripped, so emitting them here would give the shipped
        # /Od blob preprocessor inputs no other pass uses.
        self.assertEqual([flag for flag in command if flag.startswith("/D")], ["/DPSHADER", "/DA"])

    def test_finalize_requires_the_original_compile_config(self):
        with self.assertRaisesRegex(ValueError, "missing CompileConfig.yaml"):
            builder.finalize_existing(self.cache, self.shaders, "2-13-0-0", "SE", "aio")
        self.assertFalse((self.cache / "Manifest.json").exists())

    def test_captured_runtime_digest(self):
        from hlslkit.shader_digest import combine_hashes, hash_string, to_hex

        defines = ("ANISO_LIGHTING CLOUD_SHADOWS CS_HAIR CS_UTILITY DEFERRED DO_ALPHA_TEST "
                   "DYNAMIC_CUBEMAPS EFFECTS11 EXP_HEIGHT_FOG EXTENDED_MATERIALS EXTENDED_TRANSLUCENCY "
                   "GLINT IBL ISL LIGHT_LIMIT_FIX LOD_BLENDING SCREEN_SPACE_SHADOWS SKINNED SKYLIGHTING "
                   "SSS TERRAIN_BLENDING TERRAIN_SHADOWS TERRAIN_VARIATION TRUE_PBR VANILLA_FRESNEL VC "
                   "VOLUMETRIC_SHADOWS WATER_EFFECTS WETNESS_EFFECTS")
        self.write_config(entries=[{"entry": "Lighting:Pixel:11001B", "defines": defines.split()}],
                          common=["PSHADER", "D3DCOMPILE_DEBUG", "D3DCOMPILE_SKIP_OPTIMIZATION"])
        _, key = builder.cache_shader_permutations(self.config, "SE")["Lighting/11001B.pso"]
        source_and_globals = int("35d5c398b0f0357c1362c8fd70e9af19", 16)
        self.assertEqual(to_hex(combine_hashes(source_and_globals, hash_string(key))),
                         "c9257f5becbcd8d0b5c0c79218a834be")

    @unittest.skipUnless(sys.platform == "win32", "Runtime include ordering requires Windows")
    def test_manifest_changes_with_permutation_runtime_and_includes(self):
        self.write_config(entries=[{"entry": f"Lighting:Pixel:{i}", "defines": [define]}
                                   for i, define in enumerate(("ALPHA", "BETA"))])
        (self.shaders / "Lighting.hlsl").write_text('#include "Shared.hlsli"\n', encoding="utf-8")
        include = self.shaders / "Shared.hlsli"
        include.write_text("float value = 1;\n", encoding="utf-8")
        (self.cache / "Lighting").mkdir()
        for i in range(2):
            (self.cache / f"Lighting/{i}.pso").write_bytes(b"DXBC")

        def manifest(runtime):
            builder.write_shader_cache_manifest(self.cache, self.shaders, runtime, self.config)
            return json.loads((self.cache / "Manifest.json").read_text())["entries"]

        original = manifest("SE")
        self.assertEqual(len(original), 2)
        hashes = json.loads((self.cache / "Manifest.json").read_text())["bytecodeHashes"]
        self.assertEqual(hashes, {path: "47dbde411bf6c8c03263732723a46892" for path in original})
        self.assertNotEqual(original["Lighting/0.pso"], original["Lighting/1.pso"])
        self.assertEqual(original, manifest("SE"))
        for path, digest in manifest("VR").items():
            self.assertNotEqual(digest, original[path])
        include.write_text("float value = 2;\n", encoding="utf-8")
        for path, digest in manifest("SE").items():
            self.assertNotEqual(digest, original[path])

    @unittest.skipUnless(sys.platform == "win32", "Runtime include ordering requires Windows")
    def test_unknown_blob_does_not_replace_manifest(self):
        self.write_config()
        (self.cache / "Lighting").mkdir()
        (self.cache / "Lighting/FFFF.pso").write_bytes(b"DXBC")
        manifest = self.cache / "Manifest.json"
        manifest.write_text("original", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "No compile configuration"):
            builder.write_shader_cache_manifest(self.cache, self.shaders, "SE", self.config)
        self.assertEqual(manifest.read_text(), "original")


class NativeLLFCachePolicyTests(unittest.TestCase):
    def test_native_suite_is_default_disabled_without_stripping_baseline_llf(self):
        for runtime in ("SE", "VR"):
            with self.subTest(runtime=runtime):
                strip, included, disabled = builder.profile_strip_defines(ROOT, "aio", runtime)
                self.assertIn("DX12", included)
                self.assertIn("DX12", disabled)
                self.assertNotIn("LIGHT_LIMIT_FIX", strip)
                self.assertNotIn("NativeLLF", included)
                self.assertNotIn("DX12Resources", included)
                self.assertNotIn("DX12NativeScene", included)

    def test_native_cache_identity(self):
        self.assertEqual(builder.native_llf_cache_path("Lighting/ABC.pso"), "Lighting/ABC-NativeLLF-Od.pso")
        self.assertEqual(builder.native_llf_key("Lighting:Pixel:DEFERRED TRUE_PBR "),
                         "Lighting:Pixel:DEFERRED LIGHT_LIMIT_FIX NATIVE_LLF=1 TRUE_PBR ")
        self.assertTrue(builder.skips_optimization("Lighting/ABC-NativeLLF-Od.pso"))
        self.assertTrue(builder.native_llf_candidate("Lighting/ABC.pso", "Lighting.hlsl"))
        self.assertFalse(builder.native_llf_candidate("Lighting/ABC.vso", "Lighting.hlsl"))
        self.assertFalse(builder.native_llf_available(ROOT, "VR"))


class AffectedExtraRequestTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.shaders = Path(self.temp.name) / "Shaders"
        for name, text in {"Common/Math.hlsli": "", "Common/Color.hlsli": '#include "Common/Math.hlsli"\n',
                           "Grass.hlsl": '#include "Common/Color.hlsli"\n', "Sky.hlsl": ""}.items():
            path = self.shaders / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        self.changed = Path(self.temp.name) / "changed.txt"
        self.requests = {"grass": {"source": "Grass.hlsl"}, "sky": {"source": "Sky.hlsl"}}

    def select(self, *paths):
        self.changed.write_text("\n".join(paths), encoding="utf-8")
        return set(builder.affected_extra_requests(self.requests, self.shaders, self.changed))

    def test_narrows_to_changed_sources_and_transitive_includes(self):
        for path, expected in (("package/Shaders/Sky.hlsl", {"sky"}),
                               ("features/Some Feature/Shaders/Common/Math.hlsli", {"grass"}),
                               ("docs/readme.md", set())):
            with self.subTest(path=path):
                self.assertEqual(self.select(path), expected)

    def test_compiles_everything_when_the_narrowing_is_unprovable(self):
        for paths in ((), (".github/configs/shader-cache-inputs.json",), ("tools/build-shader-cache.py",),
                      ("tools/validate-runtime-shaders.py",),
                      ("src/Features/PhysicalSky/ShaderPrograms.def",), ("tests/shaders/Test.hlsl",),
                      ("package/Shaders/Deleted.hlsli",)):
            with self.subTest(paths=paths):
                self.assertEqual(self.select(*paths), {"grass", "sky"})
        self.changed.unlink()
        self.assertEqual(set(builder.affected_extra_requests(self.requests, self.shaders, self.changed)),
                         {"grass", "sky"})

    def test_compile_extra_forwards_the_changed_list(self):
        argv = ["build-shader-cache.py", "--compile-extra", "cache", "--shader-dir", "shaders", "--fxc",
                "fxc.exe", "--runtime", "VR", "--changed-list-file", str(self.changed)]
        with patch.object(builder, "compile_extra_shaders") as compile_extra, patch.object(sys, "argv", argv):
            builder.main()
        self.assertEqual(compile_extra.call_args.args[5], self.changed)


if __name__ == "__main__":
    unittest.main()
