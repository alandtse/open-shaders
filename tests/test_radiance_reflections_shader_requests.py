import importlib.util
import re
import shutil
import struct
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
        self.assertIn('TerrainReflection(P, N, R, roughness, terrainT)', texts)

    def test_water_fallback_precedes_existing_ssr_and_is_unbound(self):
        water = (ROOT / 'package/Shaders/Water.hlsl').read_text()
        runtime = (ROOT / 'src/Features/RadianceReflections.cpp').read_text()
        deferred = (ROOT / 'src/Deferred.cpp').read_text()
        self.assertIn('RrWaterHeight : register(t12)', water)
        self.assertIn('RrWaterAlbedo : register(t13)', water)
        self.assertLess(water.index('reflectionColor = RrWaterFallback('),
                        water.index('reflectionColor = lerp(reflectionColor, finalSsrReflectionColor, ssrFraction)'))
        self.assertIn('PSSetShaderResources(kWaterSlots[i], 1, &views[i])', runtime)
        self.assertIn('PSGetShaderResources(kWaterSlots[i], 1, currentView.put())', runtime)
        self.assertLess(deferred.index('radianceReflections.ClearWaterBindings()'), deferred.index('radianceCascades.Draw('))


    def test_water_layout_and_include_graph(self):
        water = ROOT / 'package/Shaders/Water.hlsl'
        header = (ROOT / 'src/Features/RadianceReflections.h').read_text()
        runtime = (ROOT / 'src/Features/RadianceReflections.cpp').read_text()
        source = water.read_text()
        cpp = re.search(r'struct alignas\(16\) WaterCB\s*\{(.*?)\};', header, re.S)[1]
        hlsl = re.search(r'cbuffer RRWater[^\{]*\{(.*?)\};', source, re.S)[1]
        fields_cpp = [(ty,int(n or 1)) for ty,n in re.findall(r'\b(float|uint|int)\s+\w+(?:\[(\d+)\])?;', cpp)]
        fields_hlsl = [(ty,int(n or 1)) for ty,n in re.findall(r'\b(float|uint|int)([234]?)\s+\w+;', hlsl)]
        self.assertEqual(fields_cpp, fields_hlsl)
        self.assertEqual(sum(n*4 for _,n in fields_cpp),48)
        slots = {int(n) for n in re.findall(r'RrWater\w+ : register\(t(\d+)\)', source)}
        runtime_slots = {int(n) for n in re.findall(r'\d+',re.search(r'kWaterSlots\[6\] = \{([^}]+)\}',header)[1])}
        self.assertEqual(slots,runtime_slots)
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
        self.assertIn('cb.distance = settings.TerrainDistance',runtime)
        self.assertIn('cb.steps = (uint)settings.TerrainSteps',runtime)
        self.assertIn('probes.albedoOrigin',runtime)
        self.assertIn('RrWaterAlbedoOrigin',source)
        self.assertIn('ShadeReflectionTerrain(n, albedo',source)
        self.assertIn('ShadeReflectionTerrain(normal, albedo', (SHADERS/'Terrain.hlsli').read_text())

    def test_bounds_and_terrain_history(self):
        shader = (SHADERS/'TerrainBoundsCS.hlsl').read_text()
        shared = (ROOT/'package/Shaders/Common/ReflectionTerrain.hlsli').read_text()
        trace = (SHADERS/'ResolveCS.hlsl').read_text()
        temporal = (SHADERS/'TemporalCS.hlsl').read_text()
        runtime = (ROOT/'src/Features/RadianceReflections.cpp').read_text()
        self.assertIn('local.x == 15 && local.y == 15',shader)
        self.assertIn('GroupMemoryBarrierWithGroupSync',shader)
        self.assertIn('min(origin.z + ray.z * t, origin.z + ray.z * tileEnd) > upper + 0.01',shared)
        self.assertIn('float q = 2 * (a + c - 2 * b)',shared)
        # A bilinear saddle along a diagonal can cross the ray even if both endpoints are clear.
        a,b,c = 1.0,-1.0,1.0
        q=2*(a+c-2*b); l=c-a-q; f=-l/(2*q)
        self.assertAlmostEqual(f,0.5)
        self.assertLess(a+l*f+q*f*f,0)
        # Bilinear tile maximum must include the next tile's shared border.
        data = [[0]*17 for _ in range(17)]; data[16][16]=10
        self.assertEqual(max(max(row) for row in data),10)
        self.assertNotIn('OutTerrainHit',trace)
        self.assertNotIn('TerrainHit : register',temporal)
        self.assertNotIn('texTerrainHit',runtime)
        self.assertNotIn('texTerrainHit', (ROOT/'src/Features/RadianceReflections.h').read_text())
        self.assertEqual(trace.count('EncodeTerrainSource('), 1)
        self.assertIn('TerrainHeight : register(t12)',temporal)
        self.assertIn('hit - 2 * n * dot(hit - surface, n)',temporal)
        self.assertIn('TerrainRayOriginMS(P, normalVS) + TerrainRayDirectionWS(rayVS) * hitT',temporal)
        self.assertIn('ReflectionSourceKind(previousSource)',temporal)
        self.assertIn('ReflectionTerrainHeight(TerrainHeight, samplerLinearClamp, oldXY, oldZ)',temporal)
        self.assertIn('length(float3(nowXY - oldXY, nowZ - oldZ))',temporal)
        self.assertIn('texSource[current ^ 1]->srv.get(), terrainHeight',runtime)
        self.assertIn('context->CSSetShaderResources(0, 13, srvs)',runtime)
        self.assertIn('texSource[current]->uav.get() };',runtime)
        self.assertIn('context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr)',runtime)
        self.assertIn('context->Dispatch(desc.Width, desc.Height, 1)',runtime)
        self.assertIn('terrainBounds',runtime)

    def test_packed_terrain_source_precision(self):
        common = (SHADERS/'Common.hlsli').read_text()
        offset = int(float(re.search(r'kTerrainCoordOffset = ([0-9.]+)', common)[1]))
        span = int(float(re.search(r'kTerrainCoordRange = ([0-9.]+)', common)[1]))
        self.assertEqual(span, 2*offset)
        self.assertIn('3.0 + (q.x + kTerrainCoordOffset) / kTerrainCoordRange',common)
        self.assertIn('round(frac(source.x) * kTerrainCoordRange) - kTerrainCoordOffset',common)
        self.assertIn('return float2(3.0, kTerrainCoordOffset)',common)
        def f32(x):
            return struct.unpack('f',struct.pack('f',x))[0]
        # Exhaustively check all 21-bit X codes against the actual R32_FLOAT representation.
        for q in range(-offset,offset):
            packed=f32(3.0+(q+offset)/span)
            if int(packed)!=3 or round((packed-3.0)*span)-offset!=q:
                self.fail(f'Packed coordinate round-trip failed at {q}')
        for q in (-offset,-123456,-1,0,1,123456,offset-1):
            self.assertEqual(f32(q),q)
        self.assertEqual(f32(offset),offset)  # invalid Y sentinel lies outside valid range
        for kind in (0,1,2,4,5):
            self.assertEqual(int(f32(kind)),kind)

    def test_capture_origin_and_readiness(self):
        capture = (ROOT/'package/Shaders/Common/ReflectionCapture.hlsli').read_text()
        runtime = (ROOT/'src/Features/RadianceReflections.cpp').read_text()
        dc = (ROOT/'src/Features/DynamicCubemaps.cpp').read_text()
        # Check the expressions, not clang-format's choice of operator spacing.
        self.assertRegex(capture, r'\boriginMS\s*-\s*captureDelta\b')
        self.assertRegex(capture, r'\bcolor\.a\s*<\s*0\.9\s*\|\|\s*age\s*>=\s*30\b')
        self.assertRegex(capture, r'\bdot\(normalize\(hit\),\s*query\)\s*<\s*0\.98\b')
        self.assertIn('dc.captureWorld[0] != world',runtime)
        self.assertIn('dc.resetCapture[0]',runtime)
        self.assertIn('envCapturePositionTexture',runtime)
        self.assertIn('envCaptureRawTexture',runtime)
        self.assertLess(dc.index('if (shader && detectShader)'),dc.index('captureWorld[index] = world'))


if __name__ == '__main__':
    unittest.main()
