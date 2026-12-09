import importlib.util
import re
import shutil
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('rr_cache_builder', ROOT / 'tools/build-shader-cache.py')
builder = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(builder)
SHADERS = ROOT / 'features/Radiance Reflections/Shaders/RadianceReflections'


class RadianceReflectionsTests(unittest.TestCase):
    def test_flat_compute_and_composite_requests(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            shutil.copytree(ROOT / 'features/Radiance Reflections', root / 'features/Radiance Reflections')
            (root / 'package/Shaders').mkdir(parents=True)
            shutil.copyfile(ROOT / 'package/Shaders/DeferredCompositeCS.hlsl', root / 'package/Shaders/DeferredCompositeCS.hlsl')
            (root / 'src/Features').mkdir(parents=True)
            shutil.copyfile(ROOT / "src/Features/DynamicCubemaps.h", root / "src/Features/DynamicCubemaps.h")
            enabled = {'ScreenSpaceGI', 'DynamicCubemaps'}
            se = builder.default_standalone_requests([], 'SE', root, enabled, set())
            vr = builder.default_standalone_requests([], 'VR', root, enabled, set())
            self.assertEqual({r['source'] for r in se if r['source'].startswith('RadianceReflections/')},
                             {f'RadianceReflections/{n}CS.hlsl' for n in ('Trace', 'Prep', 'Temporal', 'Spatial', 'Pack', 'Capture', 'HiZ', 'Resolve', 'TerrainBounds')})
            resolve = [dict(r['defines']) for r in se if r['source'] == 'RadianceReflections/ResolveCS.hlsl']
            self.assertEqual({('IBL' in d, 'PHYSICAL_SKY' in d) for d in resolve}, {(a,b) for a in (False,True) for b in (False,True)})
            self.assertEqual(sum(r['source'] == 'RadianceReflections/TraceCS.hlsl' for r in se), 1)
            self.assertFalse(any('MOMENTS' in dict(r['defines']) for r in se if r['source'].startswith('RadianceReflections/')))
            composite = [dict(r['defines']) for r in se if r['source'] == 'DeferredCompositeCS.hlsl' and 'RADIANCE_REFLECTIONS' in dict(r['defines'])]
            self.assertEqual(len(composite), 16)
            modes = ((False, False, False), (True, False, False), (True, True, False), (True, False, True))
            self.assertEqual({('RADIANCE_CASCADES' in d, 'SSGI' in d, 'SSGI_AO_ONLY' in d, 'SSGI_SPECULAR' in d, 'INTERIOR' in d) for d in composite},
                             {(rc, gi, ao, spec, inside) for rc in (False, True) for gi, ao, spec in modes for inside in (False, True)})
            self.assertFalse(any(r['source'].startswith('RadianceReflections/') or 'RADIANCE_REFLECTIONS' in dict(r['defines']) for r in vr))

    def test_constants_and_explicit_trace_slots(self):
        common = (SHADERS / 'Common.hlsli').read_text()
        header = (ROOT / 'src/Features/RadianceReflections.h').read_text()
        cpp_layout = re.search(r'struct alignas\(16\) PassCB\s*\{(.*?)\};', header, re.S)[1]
        hlsl_layout = re.search(r'cbuffer RRPerPass[^\{]*\{(.*?)\};', common, re.S)[1]
        cpp = [(ty, n, int(count or 1)) for ty,n,count in re.findall(r'\b(float|uint|int)\s+(\w+)(?:\[(\d+)\])?;', cpp_layout)]
        hlsl = [(ty,n,int(count or 1)) for ty,count,n in re.findall(r'\b(float|uint|int)([234]?)\s+(\w+);', hlsl_layout)]
        self.assertEqual(cpp, hlsl)
        self.assertEqual(sum(n * 4 for _,_,n in cpp), 176)
        texts = '\n'.join((SHADERS / n).read_text() for n in ('ResolveCS.hlsl','Probes.hlsli','Terrain.hlsli'))
        slots = re.findall(r'register\(t(\d+)\)', texts)
        self.assertEqual(len(slots), len(set(slots)))
        self.assertNotIn('17', slots) # native shared depth
        self.assertIn('TERRAIN_SHADOW_REGISTER t14', texts)

    def test_water_layout_and_include_graph(self):
        water = ROOT / 'package/Shaders/Water.hlsl'
        header = (ROOT / 'src/Features/RadianceReflections.h').read_text()
        source = water.read_text()
        cpp = re.search(r'struct alignas\(16\) WaterCB\s*\{(.*?)\};', header, re.S)[1]
        hlsl = re.search(r'cbuffer RRWater[^\{]*\{(.*?)\};', source, re.S)[1]
        fields_cpp = [(ty,int(n or 1)) for ty,n in re.findall(r'\b(float|uint|int)\s+\w+(?:\[(\d+)\])?;', cpp)]
        fields_hlsl = [(ty,int(n or 1)) for ty,n in re.findall(r'\b(float|uint|int)([234]?)\s+\w+;', hlsl)]
        self.assertEqual(fields_cpp, fields_hlsl)
        self.assertEqual(sum(n*4 for _,n in fields_cpp),48)
        slots = {int(n) for n in re.findall(r'RrWater\w+ : register\(t(\d+)\)', source)}
        self.assertEqual(slots, {12, 13, 23, 24, 27, 28})
        # Traverse even inactive includes, conservatively checking every literal slot and macro alias.
        roots = [ROOT/'package/Shaders', *ROOT.glob('features/*/Shaders')]
        visited = set()
        def visit(path):
            if path in visited: return
            visited.add(path)
            text = path.read_text(errors='replace')
            if path != water:
                for n in re.findall(r'register\(t(\d+)\)|#\s*define\s+\w+\s+t(\d+)\b',text):
                    self.assertNotIn(int(n[0] or n[1]),slots,str(path))
                self.assertIsNone(re.search(r'register\((?:s12|s15|b9)\)',text),str(path))
            for include in re.findall(r'#\s*include\s+"([^"]+)"',text):
                child = next((base/include for base in [path.parent,*roots] if (base/include).is_file()),None)
                if child: visit(child)
        visit(water)

if __name__ == '__main__':
    unittest.main()
