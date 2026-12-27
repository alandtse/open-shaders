// LightLimitFix.hlsli and the shadow helpers sample through LinearSampler; declare it before the includes.
SamplerState LinearSampler : register(s0);

#include "Common/FrameBuffer.hlsli"
#include "Common/ValueNoise.hlsli"
#include "ScreenSpacePhysicalParticles/SmokeVolume/SmokeVolume.hlsli"

#if defined(SMOKE_LIGHTING)
#	define SCENE_SUNLIGHT_SAMPLER LinearSampler
#	define SKYLIGHTING_PROBE_REGISTER t50
#	include "Common/ShadowSampling.hlsli"
#	include "Common/SceneSunlight.hlsli"
#	include "ScreenSpacePhysicalParticles/ColorCompat.hlsli"
#	include "ScreenSpacePhysicalParticles/ParticleLighting.hlsli"
#	include "ScreenSpacePhysicalParticles/ParticlePointLights.hlsli"
#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif
#	include "Common/SceneAmbient.hlsli"
#endif

StructuredBuffer<SmokePuff> Puffs : register(t0);
Texture3D<float> DensityInput : register(t1);
RWTexture3D<float> DensityOutput : register(u0);
RWTexture3D<float4> LightingOutput : register(u0);

static const float SMOKE_FINE_NOISE_SCALE = 2.7f;
static const float SMOKE_FINE_NOISE_WEIGHT = 0.35f;
static const float SMOKE_EDGE_SOFTNESS = 0.35f;
// Voxels over which smoke fades out before the grid ends.
static const float SMOKE_GRID_FADE = 3.0f;
// Unrelated offsets that give every puff its own part of the noise.
static const float3 SMOKE_SEED_OFFSETS = float3(17.0f, 31.0f, 47.0f);
// Share of the sky light that reaches the middle of the thickest smoke.
static const float SMOKE_MINIMUM_SKY_LIGHT = 0.35f;
static const uint SMOKE_SUN_STEP_COUNT = 5;
static const uint SMOKE_SKY_STEP_COUNT = 3;
static const float SMOKE_SUN_STEPS[SMOKE_SUN_STEP_COUNT] = { 5.0f, 13.0f, 26.0f, 47.0f, 80.0f };
static const float SMOKE_SKY_STEPS[SMOKE_SKY_STEP_COUNT] = { 8.0f, 24.0f, 56.0f };

float3 VoxelCenter(uint3 voxel) { return (voxel + 0.5f) * VoxelSize; }

#if !defined(SMOKE_LIGHTING)
[numthreads(8, 8, 8)] void DensityMain(uint3 voxel : SV_DispatchThreadID) {
	const float3 position = VoxelCenter(voxel);
	float extinction = 0.0f;
	[branch] if (all(position + VoxelSize > BoxMin) && all(position - VoxelSize < BoxMax))
	{
		[loop] for (uint index = 0; index < PuffCount; ++index)
		{
			const SmokePuff puff = Puffs[index];
			const float3 offset = position - puff.Center;
			const float distanceSquared = dot(offset, offset) / max(puff.Radius * puff.Radius, EPSILON_DIVISION);
			if (distanceSquared >= 1.0f)
				continue;
			// The noise travels with its puff, so wisps rise with the smoke instead of sliding through it.
			const float3 noisePosition = offset * NoiseFrequency + puff.Seed * SMOKE_SEED_OFFSETS - float3(0.0f, 0.0f, puff.Age * Churn);
			const float detail = lerp(ValueNoise::Evaluate3(noisePosition).x, ValueNoise::Evaluate3(noisePosition * SMOKE_FINE_NOISE_SCALE).y, SMOKE_FINE_NOISE_WEIGHT);
			const float falloff = (1.0f - distanceSquared) * (1.0f - distanceSquared);
			extinction += SmokeVolume::PuffExtinction(puff.Opacity, puff.Radius) * SmokeVolume::RoofFade(puff.Ceiling - position.z, puff.Radius) * falloff *
			              smoothstep(0.0f, SMOKE_EDGE_SOFTNESS, falloff + (1.0f - Erosion) - detail);
		}
		const float3 border = min(float3(voxel) + 0.5f, float3(GridSize - voxel) - 0.5f);
		extinction *= ExtinctionScale * saturate(min(border.x, min(border.y, border.z)) / SMOKE_GRID_FADE);
	}
	DensityOutput[voxel] = extinction;
}
#else

float Transmittance(float3 position, float3 direction, bool sky)
{
	const uint stepCount = sky ? SMOKE_SKY_STEP_COUNT : SMOKE_SUN_STEP_COUNT;
	const float3 toTexture = rcp(GridSize * VoxelSize);
	float optical = 0.0f, previous = 0.0f;
	[unroll] for (uint step = 0; step < SMOKE_SUN_STEP_COUNT; ++step)
	{
		if (step >= stepCount)
			break;
		const float travel = sky ? SMOKE_SKY_STEPS[min(step, SMOKE_SKY_STEP_COUNT - 1)] : SMOKE_SUN_STEPS[step];
		// Voxels above the box may still hold an earlier frame's smoke.
		const float3 samplePosition = position + direction * travel;
		if (all(samplePosition > BoxMin) && all(samplePosition < BoxMax))
			optical += DensityInput.SampleLevel(LinearSampler, samplePosition * toTexture, 0) * (travel - previous);
		previous = travel;
	}
	return exp(-optical);
}

float3 SceneAmbientLight(float3 cameraRelative, float3 up)
{
	const float skylight = SSPPParticleLighting::SkylightVisibility(cameraRelative, up);
	const float3 ambient = Color::Ambient(max(0.0f, 0.5f * (SharedData::GetAmbient(up) + SharedData::GetAmbient(-up))));
	[branch] if (SceneAmbient::SkylightingAppliesToAmbient()) return Color::IrradianceToGamma(Color::IrradianceToLinear(ambient) * skylight);
	return 0.5f * (SceneAmbient::ApplyIBL(ambient, up, skylight, cameraRelative, true, false) +
					  SceneAmbient::ApplyIBL(ambient, -up, skylight, cameraRelative, true, false));
}

// rgb is the light scattered per unit of distance and a the extinction, so an empty voxel never darkens its neighbours.
[numthreads(8, 8, 8)] void LightingMain(uint3 voxel : SV_DispatchThreadID) {
	const float extinction = DensityInput[voxel];
	[branch] if (extinction <= EPSILON_EXTINCTION)
	{
		LightingOutput[voxel] = 0.0f;
		return;
	}
	const float3 position = VoxelCenter(voxel);
	const float3 absolute = position + VolumeOrigin;
	const float3 cameraRelative = absolute - FrameBuffer::CameraPosAdjust[0].xyz;

	const float3 up = float3(0.0f, 0.0f, 1.0f);
	const float skyVisibility = lerp(SMOKE_MINIMUM_SKY_LIGHT, 1.0f, Transmittance(position, up, true));
	const float3 ambient = SceneAmbientLight(cameraRelative, up) * skyVisibility;

	const float3 sun = SceneSunlight::GetDirectionalLighting(cameraRelative, 0) * SSPPParticleLighting::DirectionalShadow(cameraRelative, 0) *
	                   Transmittance(position, SharedData::DirLightDirection.xyz, false);
	const float3 local = ParticlePointLights::Accumulate(cameraRelative, false, ApplyLightFootprint != 0u);
	const float3 radiance = Albedo * (ambient + (sun * SunScatter + local * PointLightScatter) * SSPPColor::BRDFScale);
	LightingOutput[voxel] = float4(radiance * extinction, extinction);
}
#endif
