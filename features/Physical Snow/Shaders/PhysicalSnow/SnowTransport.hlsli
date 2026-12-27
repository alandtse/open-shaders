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
static const float STLooseSnowRaiseThreshold = .1, STCompressionDepthFloor = 1.0, STLandCompressionDepth = 9.0;
static const float STMinLooseSupply = .38, STLooseSnowFullDepth = 24.0, STNativeSnowSupply = .60, STCompressionWeight = .70;
static const float STStormChanceGain = .42, STMinLaunchSpeed = 12.0;
static const float STLipAlongScale = .25, STLipUpwindOffset = 1.5, STLipSideScale = 1.15, STSourceSideScale = .54;
static const float STSourceFloorTolerance = 15.0;
static const float STSourceLiftMin = 3.0, STSourceLiftMax = 9.0;
static const float2 STLaunchSpeedRange = float2(.73, .94);
static const float STLaunchSpeedBase = .82, STLaunchStrengthGain = .22, STLaunchStormGain = .11;
static const float STVerticalWindScale = .18;
static const float2 STVerticalSpeedClamp = float2(-10, 26), STVerticalLaunchRange = float2(10, 29);
static const float STVerticalStormGain = 10.0;
static const float STNearDropProbe = 16.0, STFarDropProbe = 28.0, STNearProbeRise = 9.0;
static const float2 STLedgeRunRange = float2(5, 14);
static const float STLedgeHeightTolerance = 16.0;
static const float STLipSpeedBoost = 1.04, STLipVerticalDamping = .74;
static const float STNextProbeDistance = 12.0, STNextProbeRise = 14.0, STMaxUpdraft = 110.0;
static const float STSpawnHeightOffset = 3.0, STLateralSpeedCap = 30.0, STLateralSpeedRatio = .26;
static const float STMinElevatedOpacity = .82;
static const float STStormByteMax = 255.0, STMinWindSpeed = 1.0, STMinWindSpeedSq = STMinWindSpeed * STMinWindSpeed;
static const float2 STStreamGate = float2(.22, .88);
static const float STStreamBase = .45, STStreamStormGain = .55, STStreamAlongScale = .55, STStreamAcrossScale = .72;
static const float STFineCellSize = .75, STFineFadeCentre = 24.0, STFineFadeStart = 552.0, STFineFadeWidth = 158.4;
static const float STMinSnowCoverage = .35, STMinSupplyChance = .22, STMinLooseOpacity = .77, STMinLooseRadius = .86;
static const float STGroundHeightTolerance = 24.0;
static const float2 STBirthSpeedGate = float2(25, 190), STGustGate = float2(.13, .87);
static const float STBirthStrengthGain = .4, STSevereGustBase = .64, STSevereGustScale = .36;
static const float STUpstreamProbeDistance = 56.0, STUpstreamProbeHeight = 44.0, STMinShearSpeed = 50.0;
static const float STLateralSeed = 31.71, STMinLateralSpread = 6.0, STShearLateralSpread = 42.0;
static const float2 STWindTransfer = float2(.57, .91);
static const float STSevereWindGain = .18, STBirthRiseBase = 7.0, STBirthRiseStrength = 9.0, STBirthRiseGust = 12.0, STShearRise = 14.0;
static const float STVerticalWindTransfer = .25;
static const float2 STVerticalWindClamp = float2(-8, 26), STBirthLiftClamp = float2(2, 9);
static const float STSevereUpdraftBase = 4.0, STSevereUpdraftGust = 5.0, STSevereOpacityGain = .24;
static const float STMinStrengthOpacity = .55;
static const float2 STGustOpacity = float2(.32, 1.08);
// Relative loose-snow supply. Keep native snow without a raised blanket responsive.
// The red channel records snow displacement; green records deformation of the underlying land.
float STLooseSnow(float raise, float2 field, float fade)
{
	float depth = SDRemainingSnow(raise, field.x) * fade;
	float compression = raise > STLooseSnowRaiseThreshold ? saturate(-field.x / max(raise, STCompressionDepthFloor)) : saturate(-min(field.x, field.y) / STLandCompressionDepth);
	float supply = raise > STLooseSnowRaiseThreshold ? lerp(STMinLooseSupply, 1.0, smoothstep(0, STLooseSnowFullDepth, depth)) : STNativeSnowSupply;
	return saturate(supply * (1 - STCompressionWeight * compression));
}
#include "ScreenSpacePhysicalParticles/Core/TransportFlow.hlsli"
bool STTop(float2 xy, out float z) { return STReadRoof(SpawnOverheadHeight, xy, z); }
uint STElevated(SSPPBurstRequest req, inout float3 pos, inout float3 velocity,
	inout float radius, inout float opacity, inout float scalar, float variation, float gate, float3 wind)
{
	const float sourceTolerance = 5, maxSpeed = 520;
	const float2 launchWind = float2(14, 125);
	const float verticalSeed = 27.12, lateralSeed = 43.7;
	bool lip = (req.PayloadID & STPayloadKindMask) == STLipPayload;
	float z;
	if (!STTop(req.Origin.xy, z) || abs(z - req.Origin.z) > sourceTolerance)
		return 2;
	float strength = saturate(req.ShapeParameters.z);
	float storm = saturate(req.ShapeParameters.x);
	STAir air = STSourceWind(req.Origin, wind);
	wind = air.flow;
	float speed = length(wind.xy);
	float chance = strength * (1 + STStormChanceGain * storm) * smoothstep(launchWind.x, launchWind.y, speed * req.ShapeParameters.y);
	if (speed < STMinLaunchSpeed || gate >= saturate(chance * max(air.supply, 1.0)) * min(1.0, air.supply)) {
		return 3;
	}
	float2 axis = wind.xy / speed, side = float2(-axis.y, axis.x);
	// Form short wind-aligned strips. At a lip distribute along the eave and bias
	// slightly upwind so that the sampled grains start on the supported side.
	float2 offset = pos.xy - req.Origin.xy;
	float2 xy = req.Origin.xy + axis * (lip ? offset.x * STLipAlongScale - STLipUpwindOffset : offset.x) + side * offset.y * (lip ? STLipSideScale : STSourceSideScale);
	float floorZ;
	if (!STTop(xy, floorZ) || abs(floorZ - z) > STSourceFloorTolerance) {
		// Returning all misses to the centre produced bright dots on thin eaves.
		return 2;
	}
	float lift = clamp(pos.z - req.Origin.z, STSourceLiftMin, STSourceLiftMax);
	float along = min(speed, maxSpeed) * lerp(STLaunchSpeedRange.x, STLaunchSpeedRange.y, variation) * (STLaunchSpeedBase + STLaunchStrengthGain * strength + STLaunchStormGain * storm);
	float vz = clamp(wind.z * STVerticalWindScale, STVerticalSpeedClamp.x, STVerticalSpeedClamp.y) + lerp(STVerticalLaunchRange.x, STVerticalLaunchRange.y, frac(variation * verticalSeed)) + storm * STVerticalStormGain;
	if (lip) {
		// Require a real drop in the direction of local flow and a clear path beyond it.
		float nearZ, farZ;
		if (!STTop(xy + axis * STNearDropProbe, nearZ) || !STTop(xy + axis * STFarDropProbe, farZ))
			return 2;
		if (nearZ > floorZ + STNearProbeRise || farZ >= floorZ - STMinDrop)
			return 1;
		// Start on snow, preserve the final few frames of travel before free flight.
		if (nearZ >= floorZ - STLedgeHeightTolerance) {
			float run = lerp(STLedgeRunRange.x, STLedgeRunRange.y, variation);
			float ledge;
			if (!STTop(xy + axis * run, ledge) || abs(ledge - floorZ) > STLedgeHeightTolerance)
				return 2;
			xy += axis * run;
			floorZ = ledge;
		}
		along *= STLipSpeedBoost;
		vz *= STLipVerticalDamping;
	} else {
		float nextZ;
		if (!STTop(xy + axis * STNextProbeDistance, nextZ) || nextZ > floorZ + STNextProbeRise)
			return 2;
		vz += clamp((nextZ - floorZ) * along / STNextProbeDistance, 0, STMaxUpdraft);
	}
	pos = float3(xy, floorZ + lift + STSpawnHeightOffset);
	velocity = float3(axis * along + side * ((frac(variation * lateralSeed) - .5) * min(STLateralSpeedCap, along * STLateralSpeedRatio)), vz);
	opacity *= lerp(STMinElevatedOpacity, 1.0, strength);
	scalar = STSkyDriftScalar;
	return all(isfinite(pos)) && all(isfinite(velocity)) ? 0u : 14u;
}
uint STBirth(SSPPBurstRequest req, inout float3 pos, inout float3 velocity,
	inout float radius, inout float opacity, inout float scalar, float randomValue, float supplyRoll)
{
	if (!STValid)
		return 13;
	// Shape the source before sampling terrain, snow depth or water at each new location.
	{
		float storm = float(STStorm) / STStormByteMax;
		float2 flow = SSPPSampleWindField(req.Origin + float3(0, 0, STWindSampleHeight)).xy;
		float speed2 = dot(flow, flow);
		if (isfinite(speed2) && speed2 > STMinWindSpeedSq) {
			float2 along = flow * rsqrt(speed2);
			float2 across = float2(-along.y, along.x);
			float2 d = pos.xy - req.Origin.xy;
			float stream = smoothstep(STStreamGate.x, STStreamGate.y, req.ShapeParameters.x) * (STStreamBase + STStreamStormGain * storm);
			pos.xy += stream * (along * dot(d, along) * STStreamAlongScale - across * dot(d, across) * STStreamAcrossScale);
		}
	}
	SDMaterial mat = SDMaterialAt(pos.xy - STMaterialBase, 1, STWrap);
	float snow = mat.first.x, potential = 0, flatSnow = 0;
	float2 cell = SDWrappedGridCell(pos.xy, float2(0, 0), BLANKET_CELL, BLANKET_TEXELS);
	float2 inside = pos.xy - float2(STMinimumCell) * BLANKET_CELL;
	if (STHasBlanket && all(inside >= 0) && all(inside < (BLANKET_TEXELS - 1) * BLANKET_CELL)) {
		float4 raw = STBlanket.SampleLevel(STWrap, SDGridUV(cell * SD_BLANKET_SAMPLE_SCALE, SD_BLANKET_SAMPLE_INVERSE_SCALE / BLANKET_TEXELS), 0);
		snow = saturate(max(snow, raw.z));
		potential = SDBlanketHeight(raw, mat);
		flatSnow = STFlat * mat.valid * saturate(raw.z) * (1 - mat.first.x);
	}
	float raise = SDInitialBlanketHeight(snow, potential, cell);
	float2 fine = 0;
	if (STHasFine) {
		float2 grid = SDWrappedGridCell(pos.xy, float2(0, 0), STFineCellSize, SD_FIELD_TEXELS);
		fine = STFine.SampleLevel(STWrap, SDGridUV(grid, 1.0 / SD_FIELD_TEXELS), 0);
		fine *= SDFieldFade(pos.xy - STOrigin, STFineFadeCentre, STFineFadeStart, 1.0 / STFineFadeWidth);
		if (mat.valid < .5 || mat.second.w >= STFullCoverage)
			fine.y = 0;
	}
	float fade = STHasBlanket ? SDBlanketFade(pos.xy, STFade) : 1;
	float height = SDSurfaceHeight(raise, fine, fade, flatSnow);
	if (!isfinite(height))
		return 14;
	if (mat.valid < .5 || snow < STMinSnowCoverage)
		return 1;
	float loose = 1;
	{
		loose = STLooseSnow(raise, fine, fade);
		float chance = lerp(STMinSupplyChance, 1, loose);
		if (supplyRoll >= chance)
			return 1;
		opacity *= lerp(STMinLooseOpacity, 1.0, loose);
		radius *= lerp(STMinLooseRadius, 1.0, loose);
	}
	{
		float severe = float(STStorm) / STStormByteMax;
		float3 ground, normal;
		bool supported = SSPP_SampleHeightField(SpawnSolidHeight, SolidHeightAvailable, SolidHeightCenter,
			SolidHeightHalfExtent, SolidHeightTexelSize, STGroundMinNormalZ, pos.xy, ground, normal);
		float water;
		float2 texel;
		uint2 dimensions;
		bool wet = SSPP_SampleHeightFieldValue(SpawnWaterHeight, WaterHeightAvailable, WaterHeightCenter,
			WaterHeightHalfExtent, WaterHeightTexelSize, pos.xy, water, texel, dimensions);
		if (!supported || min(abs(ground.z - req.Origin.z), abs(ground.z - req.Origin.z - height)) > STGroundHeightTolerance || (wet && water >= ground.z - STWaterGroundTolerance))
			return 2;
		// Reject elevated geometry. Use land as the base when the capture already includes the blanket.
		float groundZ = abs(ground.z - req.Origin.z - height) < abs(ground.z - req.Origin.z) ? ground.z - height : ground.z;
		float3 base = float3(pos.xy, groundZ + height);
		float3 wind = SSPPSampleWindField(base + float3(0, 0, STWindSampleHeight));
		STAir air = STSourceWind(base, wind);
		wind = air.flow;
		float supply = air.supply;
		float speed = length(wind.xy);
		float strength = smoothstep(STBirthSpeedGate.x, STBirthSpeedGate.y, speed * req.ShapeParameters.y);
		float chance = snow * strength * (1 + STBirthStrengthGain * req.ShapeParameters.z);
		if (!all(isfinite(wind)) || speed < STMinWindSpeed || randomValue >= saturate(chance * max(1.0, supply)) * min(1.0, supply)) {
			return 3;
		}
		float gust = smoothstep(STGustGate.x, STGustGate.y, req.ShapeParameters.x);
		gust = lerp(gust, STSevereGustBase + STSevereGustScale * gust, severe);
		float2 axis = wind.xy / speed;
		float3 upstream = SSPPSampleWindField(base + float3(-axis * STUpstreamProbeDistance, STUpstreamProbeHeight));
		float shear = (!all(isfinite(upstream))) ? 0 : saturate(length(upstream.xy - wind.xy) / max(speed, STMinShearSpeed));
		float2 lateral = float2(-axis.y, axis.x) * (frac(randomValue * STLateralSeed) * 2 - 1) * (STMinLateralSpread + shear * STShearLateralSpread);
		velocity = float3(wind.xy * lerp(STWindTransfer.x, STWindTransfer.y, gust) * (1 + STSevereWindGain * severe) + lateral, STBirthRiseBase + strength * (STBirthRiseStrength + STBirthRiseGust * gust) + shear * STShearRise + clamp(wind.z * STVerticalWindTransfer, STVerticalWindClamp.x, STVerticalWindClamp.y));
		pos.z = base.z + clamp(pos.z - req.Origin.z, STBirthLiftClamp.x, STBirthLiftClamp.y) + STSpawnHeightOffset + STLift + req.ShapeParameters.w;
		velocity.z += severe * (STSevereUpdraftBase + STSevereUpdraftGust * gust);
		opacity *= 1 + STSevereOpacityGain * severe;
		opacity *= lerp(STMinStrengthOpacity, 1.0, strength) * lerp(STGustOpacity.x, STGustOpacity.y, gust);
	}
	return all(isfinite(pos)) && all(isfinite(velocity)) ? 0u : 14u;
}
