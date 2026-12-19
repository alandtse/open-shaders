#include "Common/SnowTransportLayout.hlsli"
#include "ScreenSpacePhysicalParticles/Fields/WindFieldSampling.hlsli"
#define SD_MATERIAL_REGISTER0 t9
#define SD_MATERIAL_REGISTER1 t10
#define SD_MATERIAL_TOPOLOGY_REGISTER t11
#include "SnowDeformation/MaterialCoverage.hlsli"
Texture2D<float4> STBlanket : register(t12);
Texture2D<float2> STFine : register(t13);
SamplerState STWrap : register(s2);
cbuffer TransportData : register(b4)
{
	float2 STMaterialBase;
	int2 STMinimumCell;
	uint STStorm, STHasBlanket, STHasFine, STValid;
	float4 STFade;
	float STLift, STFlat;
	float2 STOrigin;
	float4 STWindParams;
};
#include "ScreenSpacePhysicalParticles/Core/TransportWind.hlsli"
STAir STSourceWind(float3 p, float3 wind)
{
	STAir air = STWind(SpawnOverheadHeight, SolidHeightCenter, SolidHeightAvailable ? SolidHeightHalfExtent : 0, p, wind, STWindParams);
	return air;
}
// Relative loose-snow supply. Keep native snow without a raised blanket responsive.
// The red channel records snow displacement; green records deformation of the underlying land.
float STLooseSnow(float raise, float2 field, float fade)
{
	float depth = SDRemainingSnow(raise, field.x) * fade;
	float compression = raise > .1 ? saturate(-field.x / max(raise, 1)) : saturate(-min(field.x, field.y) / 9);
	float supply = raise > .1 ? lerp(.38, 1.0, smoothstep(0, 24, depth)) : .60;
	return saturate(supply * (1 - .70 * compression));
}
#include "ScreenSpacePhysicalParticles/Core/TransportFlow.hlsli"
bool STTop(float2 xy, out float z) { return STReadRoof(SpawnOverheadHeight, xy, z); }
uint STElevated(SSPPBurstRequest req, inout float3 pos, inout float3 velocity,
	inout float radius, inout float opacity, inout float scalar, float variation, float gate, float3 wind)
{
	const float sourceTolerance = 5, maxSpeed = 520;
	const float2 launchWind = float2(14, 125);
	const float verticalSeed = 27.12, lateralSeed = 43.7;
	bool lip = (req.PayloadID & 7u) == 5u;
	float z;
	if (!STTop(req.Origin.xy, z) || abs(z - req.Origin.z) > sourceTolerance)
		return 2;
	float strength = saturate(req.ShapeParameters.z);
	float storm = saturate(req.ShapeParameters.x);
	STAir air = STSourceWind(req.Origin, wind);
	wind = air.flow;
	float speed = length(wind.xy);
	float chance = strength * (1 + .42 * storm) * smoothstep(launchWind.x, launchWind.y, speed * req.ShapeParameters.y);
	if (speed < 12 || gate >= saturate(chance * max(air.supply, 1.0)) * min(1.0, air.supply)) {
		return 3;
	}
	float2 axis = wind.xy / speed, side = float2(-axis.y, axis.x);
	// Form short wind-aligned strips. At a lip distribute along the eave and bias
	// slightly upwind so that the sampled grains start on the supported side.
	float2 offset = pos.xy - req.Origin.xy;
	float2 xy = req.Origin.xy + axis * (lip ? offset.x * .25 - 1.5 : offset.x) + side * offset.y * (lip ? 1.15 : .54);
	float floorZ;
	if (!STTop(xy, floorZ) || abs(floorZ - z) > 15) {
		// Returning all misses to the centre produced bright dots on thin eaves.
		return 2;
	}
	float lift = clamp(pos.z - req.Origin.z, 3, 9);
	float along = min(speed, maxSpeed) * lerp(.73, .94, variation) * (.82 + .22 * strength + .11 * storm);
	float vz = clamp(wind.z * .18, -10, 26) + lerp(10, 29, frac(variation * verticalSeed)) + storm * 10;
	if (lip) {
		// Require a real drop in the direction of local flow and a clear path beyond it.
		float nearZ, farZ;
		if (!STTop(xy + axis * 16, nearZ) || !STTop(xy + axis * 28, farZ))
			return 2;
		if (nearZ > floorZ + 9 || farZ >= floorZ - STMinDrop)
			return 1;
		// Start on snow, preserve the final few frames of travel before free flight.
		if (nearZ >= floorZ - 16) {
			float run = lerp(5, 14, variation);
			float ledge;
			if (!STTop(xy + axis * run, ledge) || abs(ledge - floorZ) > 16)
				return 2;
			xy += axis * run;
			floorZ = ledge;
		}
		along *= 1.04;
		vz *= .74;
	} else {
		float nextZ;
		if (!STTop(xy + axis * 12, nextZ) || nextZ > floorZ + 14)
			return 2;
		vz += clamp((nextZ - floorZ) * along / 12, 0, 110);
	}
	pos = float3(xy, floorZ + lift + 3);
	velocity = float3(axis * along + side * ((frac(variation * lateralSeed) - .5) * min(30, along * .26)), vz);
	opacity *= lerp(.82, 1.0, strength);
	scalar = -2;
	return all(isfinite(pos)) && all(isfinite(velocity)) ? 0u : 14u;
}
uint STBirth(SSPPBurstRequest req, inout float3 pos, inout float3 velocity,
	inout float radius, inout float opacity, inout float scalar, float randomValue, float supplyRoll)
{
	if (!STValid)
		return 13;
	// Shape the source before sampling terrain, snow depth or water at each new location.
	{
		float storm = float(STStorm) / 255.0;
		float2 flow = SSPPSampleWindField(req.Origin + float3(0, 0, STWindSampleHeight)).xy;
		float speed2 = dot(flow, flow);
		if (isfinite(speed2) && speed2 > 1) {
			float2 along = flow * rsqrt(speed2);
			float2 across = float2(-along.y, along.x);
			float2 d = pos.xy - req.Origin.xy;
			float stream = smoothstep(.22, .88, req.ShapeParameters.x) * (.45 + .55 * storm);
			pos.xy += stream * (along * dot(d, along) * .55 - across * dot(d, across) * .72);
		}
	}
	SDMaterial mat = SDMaterialAt(pos.xy - STMaterialBase, 1, STWrap);
	float snow = mat.first.x, potential = 0, flatSnow = 0;
	float2 cell = SDWrappedGridCell(pos.xy, float2(0, 0), BLANKET_CELL, BLANKET_TEXELS);
	float2 inside = pos.xy - float2(STMinimumCell) * BLANKET_CELL;
	if (STHasBlanket && all(inside >= 0) && all(inside < (BLANKET_TEXELS - 1) * BLANKET_CELL)) {
		float4 raw = STBlanket.SampleLevel(STWrap, SDGridUV(cell * 4, 0.25 / BLANKET_TEXELS), 0);
		snow = saturate(max(snow, raw.z));
		potential = SDBlanketHeight(raw, mat);
		flatSnow = STFlat * mat.valid * saturate(raw.z) * (1 - mat.first.x);
	}
	float raise = SDInitialBlanketHeight(snow, potential, cell);
	float2 fine = 0;
	if (STHasFine) {
		float2 grid = SDWrappedGridCell(pos.xy, float2(0, 0), .75, SD_FIELD_TEXELS);
		fine = STFine.SampleLevel(STWrap, SDGridUV(grid, 1.0 / SD_FIELD_TEXELS), 0);
		fine *= SDFieldFade(pos.xy - STOrigin, 24, 552, 1.0 / 158.4);
		if (mat.valid < .5 || mat.second.w >= .999)
			fine.y = 0;
	}
	float fade = STHasBlanket ? SDBlanketFade(pos.xy, STFade) : 1;
	float height = SDSurfaceHeight(raise, fine, fade, flatSnow);
	if (!isfinite(height))
		return 14;
	if (mat.valid < .5 || snow < .35)
		return 1;
	float loose = 1;
	{
		loose = STLooseSnow(raise, fine, fade);
		float chance = lerp(.22, 1, loose);
		if (supplyRoll >= chance)
			return 1;
		opacity *= lerp(.77, 1.0, loose);
		radius *= lerp(.86, 1.0, loose);
	}
	{
		float severe = float(STStorm) / 255.0;
		float3 ground, normal;
		bool supported = SSPP_SampleHeightField(SpawnSolidHeight, SolidHeightAvailable, SolidHeightCenter,
			SolidHeightHalfExtent, SolidHeightTexelSize, .72, pos.xy, ground, normal);
		float water;
		float2 texel;
		uint2 dimensions;
		bool wet = SSPP_SampleHeightFieldValue(SpawnWaterHeight, WaterHeightAvailable, WaterHeightCenter,
			WaterHeightHalfExtent, WaterHeightTexelSize, pos.xy, water, texel, dimensions);
		if (!supported || min(abs(ground.z - req.Origin.z), abs(ground.z - req.Origin.z - height)) > 24 || (wet && water >= ground.z - .5))
			return 2;
		// Reject elevated geometry. Use land as the base when the capture already includes the blanket.
		float groundZ = abs(ground.z - req.Origin.z - height) < abs(ground.z - req.Origin.z) ? ground.z - height : ground.z;
		float3 base = float3(pos.xy, groundZ + height);
		float3 wind = SSPPSampleWindField(base + float3(0, 0, 32));
		STAir air = STSourceWind(base, wind);
		wind = air.flow;
		float supply = air.supply;
		float speed = length(wind.xy);
		float strength = smoothstep(25, 190, speed * req.ShapeParameters.y);
		float chance = snow * strength * (1 + .4 * req.ShapeParameters.z);
		if (!all(isfinite(wind)) || speed < 1 || randomValue >= saturate(chance * max(1.0, supply)) * min(1.0, supply)) {
			return 3;
		}
		float gust = smoothstep(.13, .87, req.ShapeParameters.x);
		gust = lerp(gust, .64 + .36 * gust, severe);
		float2 axis = wind.xy / speed;
		float3 upstream = SSPPSampleWindField(base + float3(-axis * 56, 44));
		float shear = (!all(isfinite(upstream))) ? 0 : saturate(length(upstream.xy - wind.xy) / max(speed, 50));
		float2 lateral = float2(-axis.y, axis.x) * (frac(randomValue * 31.71) * 2 - 1) * (6 + shear * 42);
		velocity = float3(wind.xy * lerp(.57, .91, gust) * (1 + .18 * severe) + lateral, 7 + strength * (9 + 12 * gust) + shear * 14 + clamp(wind.z * .25, -8, 26));
		pos.z = base.z + clamp(pos.z - req.Origin.z, 2, 9) + 3 + STLift + req.ShapeParameters.w;
		velocity.z += severe * (4 + 5 * gust);
		opacity *= 1 + .24 * severe;
		opacity *= lerp(.55, 1.0, strength) * lerp(.32, 1.08, gust);
	}
	return all(isfinite(pos)) && all(isfinite(velocity)) ? 0u : 14u;
}
