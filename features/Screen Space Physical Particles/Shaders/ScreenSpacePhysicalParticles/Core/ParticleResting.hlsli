#ifndef SSPP_PARTICLE_RESTING
#define SSPP_PARTICLE_RESTING
#include "ScreenSpacePhysicalParticles/Core/RestingGeometry.hlsli"
#include "ScreenSpacePhysicalParticles/Core/WaterRipples.hlsli"
#include "ScreenSpacePhysicalParticles/HeightFieldCollision.hlsli"

static const float SSPP_RESTING_FLOW_SPACE_EXTENT = 4096.0f;
static const float SSPP_RESTING_MAXIMUM_STEP_TIME = 0.25f;
static const uint SSPP_WATER_MAXIMUM_STEPS = 16u;
static const float SSPP_WATER_MAXIMUM_HEIGHT_JUMP = 4.0f;
static const float SSPP_WATER_STEP_MIDPOINT = 0.5f;
static const float SSPP_WATER_MINIMUM_TEXEL = 1.0f;

Texture2D<float> RestingWaterHeight : register(t4);
Texture2D<float4> RestingFlowmap : register(t5);
cbuffer RestingInputs : register(b4)
{
	float RestWakeSpeed;
	float RestWindLift;
	uint RestWakeEnabled;
	float RestFlowSpeed;
	float4 RestWaterMapping;
	float4 RestFlowMapping;
	uint RestWaterAvailable;
	uint RestFeatureBudget;
	float2 RestWaterPad;
	float4 RestRippleMapping;
	float4 RestRetireCenterRadius;
};

bool RestWaterHeight(float2 xy, out float height)
{
	height = 0;
	if (RestWaterAvailable == 0 || RestWaterMapping.z <= 0)
		return false;
	return SSPP_LoadHeightFieldTexel(RestingWaterHeight, xy, RestWaterMapping.xy, RestWaterMapping.z,
		RestWaterMapping.w, height);
}

float2 RestFlow(float2 xy)
{
	if (any(RestFlowMapping.zw <= 0) || RestFlowSpeed <= 0)
		return 0;
	float2 uv = (xy / SSPP_RESTING_FLOW_SPACE_EXTENT + RestFlowMapping.xy) / RestFlowMapping.zw;
	uv.y = 1.0f - uv.y;
	if (any(uv < 0) || any(uv >= 1))
		return 0;
	uint width, height;
	RestingFlowmap.GetDimensions(width, height);
	if (width == 0 || height == 0)
		return 0;
	float2 texel = uv * float2(width, height) - 0.5f;
	int2 base = int2(floor(texel));
	int2 end = int2(width, height) - 1;
	float2 fraction = frac(texel);
	float4 a = RestingFlowmap.Load(int3(clamp(base, 0, end), 0));
	float4 b = RestingFlowmap.Load(int3(clamp(base + int2(1, 0), 0, end), 0));
	float4 c = RestingFlowmap.Load(int3(clamp(base + int2(0, 1), 0, end), 0));
	float4 d = RestingFlowmap.Load(int3(clamp(base + 1, 0, end), 0));
	float4 flow = lerp(lerp(a, b, fraction.x), lerp(c, d, fraction.x), fraction.y);
	float2 direction = flow.xy * 2 - 1;
	float speed = length(direction);
	return speed > 0.05f ? direction / speed * max(flow.w, 0.0f) * RestFlowSpeed : 0;
}

// Walks a point resting on the water surface along the flow field for one update, stopping where the
// surface ends or jumps too far. Shared by the resting keepers and the terminal landing pass.
void SSPPAdvectOnWater(float2 a_start, float a_elapsed, float2 a_ripple, inout float2 a_xy, inout float a_height)
{
	float2 flow = RestFlow(a_xy) + a_ripple;
	float2 displacement = (RestFlow(a_xy + flow * (a_elapsed * SSPP_WATER_STEP_MIDPOINT)) + a_ripple) * a_elapsed;
	if (!any(displacement != 0))
		return;
	uint steps = clamp((uint)ceil(length(displacement) / max(RestWaterMapping.w, SSPP_WATER_MINIMUM_TEXEL)),
		1u, SSPP_WATER_MAXIMUM_STEPS);
	[loop] for (uint step = 1; step <= steps; ++step)
	{
		float2 next = a_start + displacement * (float(step) / (float)steps);
		float nextHeight = a_height;
		if (!RestWaterHeight(next, nextHeight) || abs(nextHeight - a_height) > SSPP_WATER_MAXIMUM_HEIGHT_JUMP)
			return;
		a_xy = next;
		a_height = nextHeight;
	}
}

bool MaintainResting(inout float4 position, inout float4 velocity, inout float4 contact,
	SSPPSimulationProfile profile, float seed, float radius, float elapsed, out bool wake)
{
	wake = false;
	bool lostWater = false;
	bool water = contact.w == 1.0f;
	float3 normal = water ? float3(0, 0, 1) : SSPPSafeNormalize(contact.xyz, float3(0, 0, 1));
	if (water && RestWaterAvailable != 0u) {
		float2 uv = abs(position.xy - RestWaterMapping.xy);
		if (all(uv < RestWaterMapping.z)) {
			float height = position.z;
			lostWater = !RestWaterHeight(position.xy, height);
			if (!lostWater) {
				float dt = min(max(elapsed, 0), SSPP_RESTING_MAXIMUM_STEP_TIME);
				float2 ripple = SSPPWaterRippleVelocity(float3(position.xy, height), RestRippleMapping);
				const float2 start = position.xy;
				float2 advected = start;
				SSPPAdvectOnWater(start, dt, ripple, advected, height);
				position = float4(advected, height + max(profile.SurfaceOffset, 0.05f), position.w);
			}
		}
	}
	if (lostWater) {
		wake = profile.MaterialDensity > 0;
		velocity.xyz = 0;
		contact = float4(0, 0, 1, 0);
		return wake;
	}
	contact = float4(normal, water ? 1.0f : 0.0f);
	if (RestWakeEnabled == 0 || profile.MaterialDensity <= 0 || elapsed <= 0)
		return true;
	float3 launch = velocity.xyz;
	float3 materialNormal = SSPPRestingNormal(normal, seed, water);
	wake = SSPPTryWakeFromAir(position.xyz, normal, elapsed, profile, RestWakeSpeed, RestWindLift, launch,
		materialNormal);
	[branch] if (wake)
	{
		if (profile.PlateResponse > 0)
			wake = SSPPPlateClearsSurface(SSPPSampleSurfaceAir(position.xyz, normal), launch, normal, radius,
				profile, float4(materialNormal, 0), position.w, seed);
		else
			wake = SSPPClearsSurface(launch, normal, radius, profile);
	}
	velocity.xyz = launch;
	if (wake) {
		position.xyz += normal * (water ? 0 : abs(sin(SSPPRestingTilt(seed))) * max(radius, 0));
		contact = float4(SSPPRestingNormal(normal, seed, water), 0);
	}
	return true;
}
#endif
