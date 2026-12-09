#ifndef REFLECTION_TERRAIN_HLSLI
#define REFLECTION_TERRAIN_HLSLI
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/ReflectionTerrainMath.hlsli"

float2 ReflectionTerrainUV(float2 xy)
{
	return xy * SharedData::terraOccSettings.Scale.xy + SharedData::terraOccSettings.Offset.xy;
}
bool ReflectionTerrainUVValid(float2 uv)
{
	return all(uv > 0.0) && all(uv < 1.0);
}
float ReflectionTerrainHeightAtUV(Texture2D<float> heights, SamplerState samp, float2 uv)
{
	return lerp(SharedData::terraOccSettings.ZRange.x, SharedData::terraOccSettings.ZRange.y, heights.SampleLevel(samp, uv, 0));
}
bool ReflectionTerrainHeight(Texture2D<float> heights, SamplerState samp, float2 xy, out float z)
{
	const float2 uv = ReflectionTerrainUV(xy);
	const bool valid = ReflectionTerrainUVValid(uv);
	z = 0.0;
	[branch] if (valid)
		z = ReflectionTerrainHeightAtUV(heights, samp, uv);
	return valid;
}
float3 ReflectionTerrainNormal(Texture2D<float> heights, SamplerState samp, float2 xy, float footprint)
{
	uint w, h;
	heights.GetDimensions(w, h);
	float2 delta = max(abs(rcp(SharedData::terraOccSettings.Scale.xy * float2(w, h))), footprint);
	float xp, xm, yp, ym;
	bool a = ReflectionTerrainHeight(heights, samp, xy + float2(delta.x, 0), xp);
	bool b = ReflectionTerrainHeight(heights, samp, xy - float2(delta.x, 0), xm);
	bool c = ReflectionTerrainHeight(heights, samp, xy + float2(0, delta.y), yp);
	bool d = ReflectionTerrainHeight(heights, samp, xy - float2(0, delta.y), ym);
	return a && b && c && d ? normalize(float3((xm - xp) / (2 * delta.x), (ym - yp) / (2 * delta.y), 1)) : float3(0, 0, 1);
}
// March in absolute world coordinates. Stop at the map edge; never treat missing height as a hit.
// A geometric progression is approximate (thin ridges can be skipped), so keep the bound finite.
// Both tracers return a hit distance greater than 8, or zero for a miss.
float TraceReflectionTerrain(Texture2D<float> heights, SamplerState samp, float3 origin, float3 ray, float maxDist, uint steps)
{
	uint w = 0u, h = 0u;
	heights.GetDimensions(w, h);
	if (w == 0 || h == 0 || maxDist <= 0 || steps == 0)
		return 0.0;
	const float2 originUV = ReflectionTerrainUV(origin.xy);
	if (!ReflectionTerrainUVValid(originUV))
		return 0.0;
	const float height = ReflectionTerrainHeightAtUV(heights, samp, originUV);
	if (origin.z < height - 8.0)
		return 0.0;
	if (ray.z >= 0 && origin.z >= SharedData::terraOccSettings.ZRange.y)
		return 0.0;
	float lo = 0, prevGap = origin.z - height;
	float growth = pow(max(maxDist / 32.0, 1.0), rcp(max((float)steps - 1.0, 1.0)));
	float t = min(32.0, maxDist);
	float hitT = 0.0;
	[loop] for (uint i = 0; i < steps; ++i)
	{
		const float3 p = origin + t * ray;
		const float2 uv = ReflectionTerrainUV(p.xy);
		if (!ReflectionTerrainUVValid(uv))
			break;
		const float gap = p.z - ReflectionTerrainHeightAtUV(heights, samp, uv);
		if (prevGap > 0 && gap <= 0) {
			float hi = t;
			if (hi <= 8.0)
				break;
			if (lo <= 8.0) {
				const float3 cutoff = origin + ray * 8.0;
				const float2 cutoffUV = ReflectionTerrainUV(cutoff.xy);
				if (!ReflectionTerrainUVValid(cutoffUV))
					break;
				if (cutoff.z <= ReflectionTerrainHeightAtUV(heights, samp, cutoffUV))
					break;
				lo = 8.0;
			}
			bool validBracket = true;
			[unroll] for (uint j = 0; j < 5; ++j)
			{
				const float mid = 0.5 * (lo + hi);
				const float3 q = origin + ray * mid;
				const float2 midUV = ReflectionTerrainUV(q.xy);
				validBracket = validBracket && ReflectionTerrainUVValid(midUV);
				[branch] if (validBracket)
				{
					if (q.z > ReflectionTerrainHeightAtUV(heights, samp, midUV))
						lo = mid;
					else
						hi = mid;
				}
			}
			hitT = validBracket && hi > 8.0 ? hi : 0.0;
			break;
		}
		prevGap = gap;
		lo = t;
		if (t >= maxDist)
			break;
		t = min(t * growth, maxDist);
	}
	return hitT;
}
// The bounds cover the bilinear cells whose lower texel is in a 16x16 tile.
// The ray is advanced to actual cell/tile boundaries, not exponentially spaced samples.
// A skipped tile is proven above its maximum, including the bilinear border.
float ReflectionBoundary(float2 texel, float2 selected, float2 velocity, float width)
{
	float2 tile = floor(selected / width);
	float2 boundary = (tile + (velocity > 0 ? 1.0 : 0.0)) * width;
	float2 distance = (boundary - texel) / (abs(velocity) > 1e-9 ? velocity : 1.0);
	distance = abs(velocity) > 1e-9 ? max(distance, 0.0) : 1e30;
	return min(distance.x, distance.y);
}
float ReflectionGap(Texture2D<float> heights, SamplerState samp, float3 p)
{
	const float2 uv = ReflectionTerrainUV(p.xy);
	float gap = 1e30;
	[branch] if (ReflectionTerrainUVValid(uv))
		gap = p.z - ReflectionTerrainHeightAtUV(heights, samp, uv);
	return gap;
}
// Select the fallback before entering either trace. Do not query unbound bounds.
bool ReflectionTerrainBoundsReady(Texture2D<float> heights, Texture2D<float> bounds, bool enabled)
{
	[branch] if (!enabled)
		return false;
	uint w = 0u, h = 0u, bw = 0u, bh = 0u;
	heights.GetDimensions(w, h);
	bounds.GetDimensions(bw, bh);
	return w >= 2u && h >= 2u && bw == (w + 15u) / 16u && bh == (h + 15u) / 16u;
}

float TraceReflectionTerrainBounded(Texture2D<float> heights, Texture2D<float> bounds, SamplerState samp,
	float3 origin, float3 ray, float maxDist, uint steps)
{
	uint w = 0u, h = 0u;
	heights.GetDimensions(w, h);
	const float2 originUV = ReflectionTerrainUV(origin.xy);
	if (!ReflectionTerrainUVValid(originUV) || steps == 0u)
		return 0.0;
	const float z = ReflectionTerrainHeightAtUV(heights, samp, originUV);
	if (origin.z < z - 8.0)
		return 0.0;
	if (ray.z >= 0 && origin.z >= SharedData::terraOccSettings.ZRange.y)
		return 0.0;
	float2 size = float2(w, h);
	float2 start = ReflectionTerrainUV(origin.xy) * size - 0.5;
	float2 velocity = ray.xy * SharedData::terraOccSettings.Scale.xy * size;
	// Bound the segment to the valid bilinear interior. No interpolation with an absent map texel.
	if (any(start < 0) || any(start >= size - 1))
		return 0.0;
	float2 mapBoundary = velocity > 0 ? size - 1 : 0;
	float2 mapExit = (mapBoundary - start) / (abs(velocity) > 1e-9 ? velocity : 1.0);
	mapExit = abs(velocity) > 1e-9 ? max(mapExit, 0.0) : 1e30;
	maxDist = min(maxDist, min(mapExit.x, mapExit.y));
	float t = 0;
	uint fine = 0;
	float hitT = 0.0;
	[loop] for (uint i = 0; i < steps * 4 && t < maxDist; ++i)
	{
		// Directional epsilon only selects the cell on the forward side of a boundary.
		float2 at = start + velocity * t;
		float2 cell = at + sign(velocity) * 1e-4;
		if (any(cell < 0) || any(cell >= size - 1))
			break;
		uint2 tile = (uint2)floor(cell / 16.0);
		float tileEnd = min(maxDist, t + max(ReflectionBoundary(at, cell, velocity, 16.0), max(0.001, t * 1e-6)));
		float upper = lerp(SharedData::terraOccSettings.ZRange.x, SharedData::terraOccSettings.ZRange.y, bounds.Load(int3(tile, 0)));
		if (min(origin.z + ray.z * t, origin.z + ray.z * tileEnd) > upper + 0.01) {
			t = tileEnd;
			continue;
		}
		if (++fine > steps)
			break;
		float end = min(maxDist, t + max(ReflectionBoundary(at, cell, velocity, 1.0), max(0.001, t * 1e-6)));
		// A bilinear height along a straight ray is quadratic within a cell. Check its interior minimum,
		// so an above-to-above segment cannot jump over a narrow ridge within that cell.
		float a = ReflectionGap(heights, samp, origin + ray * t);
		float b = ReflectionGap(heights, samp, origin + ray * ((t + end) * 0.5));
		float c = ReflectionGap(heights, samp, origin + ray * end);
		float f = ReflectionGapMinimumFraction(a, b, c);
		float minT = lerp(t, end, f);
		float minGap = ReflectionGap(heights, samp, origin + ray * minT);
		float hi = c <= 0 ? end : minT;
		if (a > 0 && (c <= 0 || minGap <= 0)) {
			if (minGap <= 0 && minT < hi)
				hi = minT;
			float lo = t;
			// Resolve the self-hit cutoff even if the bracket is already narrower than the tolerance.
			if (hi <= 8.0)
				break;
			if (lo <= 8.0) {
				if (ReflectionGap(heights, samp, origin + ray * 8.0) <= 0.0)
					break;
				lo = 8.0;
			}
			[loop] for (uint j = 0; j < 24 && hi - lo > 0.25; ++j)
			{
				float mid = (lo + hi) * 0.5;
				if (ReflectionGap(heights, samp, origin + ray * mid) > 0)
					lo = mid;
				else
					hi = mid;
			}
			hitT = hi > 8.0 ? hi : 0.0;
			break;
		}
		if (end <= t)
			break;
		t = end;
	}
	return hitT;
}
float3 ReflectionTerrainAlbedo(Texture2D<float4> map, float2 absoluteXY, int2 originCell, float fallback)
{
	float3 base = ColorManagement::SceneToLinear(fallback.xxx);
	uint w, h;
	map.GetDimensions(w, h);
	if (w != 256 || h != 257)
		return base;
	float4 average = map.Load(int3(0, 256, 0));
	if (average.a > 1e-4)
		base = average.rgb;
	float2 grid = absoluteXY / 64.0 - 0.5;
	int2 cell = (int2)floor(grid);
	float2 f = frac(grid);
	float4 sum = 0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		int2 c = cell + int2(k & 1, k >> 1);
		float weight = ((k & 1) ? f.x : 1 - f.x) * ((k & 2) ? f.y : 1 - f.y);
		if (all(c >= originCell) && all(c < originCell + 256)) {
			const float4 stored = map.Load(int3(c & 255, 0));
			const float confidence = saturate(stored.a / 8.0);
			sum += weight * float4(stored.rgb * confidence, confidence);
		}
	}
	return max(0, sum.rgb + saturate(1 - sum.a) * base);
}
// Shared surface shading. The caller supplies the native terrain shadow visibility.
#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif
#if defined(PHYSICAL_SKY)
#	include "Common/AtmosphereTransmittance.hlsli"
#endif
float3 ShadeReflectionTerrain(float3 n, float3 albedo, float visibility, float3 positionMS,
	uint flags, Texture3D<float> sunProbes, SamplerState samp
#if defined(PHYSICAL_SKY)
	,
	Texture2D<float4> sunTransmittance
#endif
)
{
	if ((flags & 8u) && SharedData::skylightingSettings.ShadowDataAvailable) {
		uint3 dims = max(SharedData::skylightingSettings.ArrayDims, uint3(1, 1, 1));
		float3 volume = max(SharedData::skylightingSettings.ProbeArrayWorldSize, 10000.0) * float3(1, 1, 0.5);
		float3 cell = (positionMS + n * 32 - SharedData::skylightingSettings.PosOffset.xyz) / volume * dims + dims * 0.5;
		if (all(cell >= 0.0) && all(cell < (float3)dims)) {
			float3 grid = cell - 0.5;
			int3 base = (int3)floor(grid);
			float3 f = frac(grid);
			float sun = 0, sum = 0;
			[unroll] for (uint k = 0; k < 8; ++k)
			{
				int3 o = int3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
				int3 at = base + o;
				float3 w = lerp(1 - f, f, (float3)o);
				float weight = w.x * w.y * w.z;
				if (all(at >= 0) && all(at < (int3)dims)) {
					sun += weight * sunProbes.Load(int4(((uint3)at + SharedData::skylightingSettings.ArrayOrigin.xyz) % dims, 0));
					sum += weight;
				}
			}
			if (sum > 1e-4)
				visibility *= lerp(1.0, sun / sum, saturate(min(min(min(cell.x, cell.y), cell.z), min(min(dims.x - cell.x, dims.y - cell.y), dims.z - cell.z))));
		}
	}
	float3 sun = Color::DirectionalLight(SharedData::DirLightColor.rgb, SharedData::linearLightingSettings.isDirLightLinear);
#if defined(PHYSICAL_SKY)
	if ((flags & 32u) && SharedData::physSkyData.enabled)
		sun *= AtmosphereTransmittance::SampleDirectional(sunTransmittance, samp);
#endif
	float3 ambient = Color::Ambient(max(0, SharedData::GetAmbient(n)));
#if defined(IBL)
	if ((flags & 16u) && SharedData::iblSettings.EnableIBL)
		ambient = ImageBasedLighting::GetDiffuseIBL(ambient, -n, positionMS);
#endif
	return max(0, ColorManagement::SceneToLinear(sun * saturate(dot(n, SharedData::DirLightDirection.xyz)) * visibility + ambient) * albedo);
}
#endif
