import contextlib
import importlib.util
import io
import tempfile
import unittest
from pathlib import Path

if importlib.util.find_spec("hlslkit") is None:
    raise unittest.SkipTest("hlslkit is not installed")

ROOT = Path(__file__).parents[1]
SPEC = importlib.util.spec_from_file_location("validate_runtime_shaders", ROOT / "tools/validate-runtime-shaders.py")
validator = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(validator)


class RuntimeShaderSelectionTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.shaders = self.root / "Shaders"
        for name, text in {"Common/Math.hlsli": "", "Blur/BlurCS.hlsl": '#include "Common/Math.hlsli"\n',
                           "Glow/GlowCS.hlsl": "", "Root.hlsl": ""}.items():
            self.write(self.shaders / name, text)
        self.write(self.root / "src/Glow.cpp", 'shaderInfos.push_back({ &glowCompute, "GlowCS.hlsl", {} });')
        self.write(self.root / "src/Other.cpp", "")
        self.jobs = {("Root.hlsl", "ps_5_0", "main"): {()}, ("Blur/BlurCS.hlsl", "cs_5_0", "main"): {()}, ("Glow/GlowCS.hlsl", "cs_5_0", "main"): {()}}
        self.builder = validator.load_builder()

    def write(self, path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def select(self, *paths):
        changed = self.root / "changed.txt"
        self.write(changed, "\n".join(paths))
        with contextlib.redirect_stdout(io.StringIO()):
            jobs = validator.select_affected(self.builder, self.jobs, self.shaders, changed, self.root)
        return {key[0].split("/")[0] for key in jobs}

    def test_keeps_changed_shaders_their_includers_and_those_named_by_changed_code(self):
        for path, expected in (("package/Shaders/Common/Math.hlsli", {"Blur"}),
                               ("features/Glow/Shaders/Glow/GlowCS.hlsl", {"Glow"}),
                               ("src/Glow.cpp", {"Glow"}),
                               ("src/Other.cpp", set())):
            with self.subTest(path=path):
                self.assertEqual(self.select(path), expected)

    def test_keeps_everything_when_the_change_set_cannot_be_narrowed(self):
        for paths in ((), (".github/configs/runtime-shader-variants.json",), ("tools/validate-runtime-shaders.py",),
                      ("src/Features/PhysicalSky/ShaderPrograms.def", "package/Shaders/Root.hlsl"),
                      ("package/Shaders/Deleted.hlsli",)):
            with self.subTest(paths=paths):
                self.assertEqual(self.select(*paths), {"Blur", "Glow", "Root.hlsl"})


if __name__ == "__main__":
    unittest.main()
