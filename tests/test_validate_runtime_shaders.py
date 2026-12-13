import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("validate_runtime_shaders", ROOT / "tools/validate-runtime-shaders.py")
validator = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(validator)


class RuntimeShaderDiscoveryTests(unittest.TestCase):
    """Checks the sweep's job list against the real tree; compiling it needs fxc and is left to CI."""

    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.shader_dir = Path(temp.name) / "Shaders"
        validator.builder.stage_merged_shaders(cls.shader_dir)
        config = json.loads(validator.VARIANTS_FILE.read_text(encoding="utf-8"))
        cls.jobs, cls.skip = validator.build_jobs(cls.shader_dir, config)

    def test_every_profile_has_a_stage_define(self):
        unknown = sorted({profile for _, profile, _ in self.jobs if profile[:2] not in validator.STAGE_DEFINES})
        self.assertEqual(unknown, [])

    def test_every_job_names_an_existing_shader(self):
        staged = {path.relative_to(self.shader_dir).as_posix().lower() for path in self.shader_dir.rglob("*.hlsl*")}
        missing = sorted({shader for shader, _, _ in self.jobs if shader.lower() not in staged})
        self.assertEqual(missing, [])

    def test_every_shader_named_by_cpp_is_compiled(self):
        unswept = validator.find_unswept(self.shader_dir, self.jobs, self.skip)
        self.assertEqual(unswept, [], f"add their entries to {validator.VARIANTS_FILE.name}")


if __name__ == "__main__":
    unittest.main()
