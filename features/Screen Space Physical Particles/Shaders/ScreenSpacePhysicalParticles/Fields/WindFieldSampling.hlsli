#ifndef SSPP_FORCE_FIELD_SAMPLING
#define SSPP_FORCE_FIELD_SAMPLING
#include "Common/Math.hlsli"
#define SSPP_FORCE_FIELD_EXTERNAL_CASCADES
#include "ScreenSpacePhysicalParticles/Fields/WindFieldCascade.hlsli"
#undef SSPP_FORCE_FIELD_EXTERNAL_CASCADES
#include "ScreenSpacePhysicalParticles/Fields/WindFieldLattice.hlsli"

Texture3D<float4> SSPPForceVelocity0 : register(t25);
Texture3D<float4> SSPPForceVelocity1 : register(t26);
Texture3D<float4> SSPPForceVelocity2 : register(t27);
Texture3D<float4> SSPPForceVelocity3 : register(t28);
SamplerState SSPPForceSampler : register(s5);

cbuffer SSPPForceMapping : register(b6)
{
	float4 SSPPForceOriginsCellSizes[4];
	uint SSPPForceEnabled;
	float SSPPAirDensity;
	float SSPPUnitsPerMeter;
	float SSPPForceMappingPadding;
};

uint3 SSPPForceDimensions(uint cascade)
{
	return CascadeVelocityDimensions(SSPPForceVelocity0, SSPPForceVelocity1, SSPPForceVelocity2, SSPPForceVelocity3, cascade);
}

// Velocity alpha marks solid cells so trilinear weights can be renormalized without extra reads.
float3 SSPPSampleWindField(float3 worldPosition)
{
	if (SSPPForceEnabled == 0)
		return 0.0f;
	float3 velocity = 0.0f;
	float remaining = 1.0f;
	[unroll] for (uint cascade = 0; cascade < 4; ++cascade)
	{
		float4 mapping = SSPPForceOriginsCellSizes[cascade];
		uint3 dimensions = SSPPForceDimensions(cascade);
		float3 cellPosition = (worldPosition - mapping.xyz) / mapping.w;
		float weight = WindFieldBlendWeight(cellPosition, dimensions);
		if (weight > 0.0f) {
			float3 uvw = cellPosition / dimensions;
			float4 sample = SampleCascadeVelocity(SSPPForceVelocity0, SSPPForceVelocity1, SSPPForceVelocity2, SSPPForceVelocity3,
				cascade, SSPPForceSampler, uvw);
			float fluidWeight = 1.0f - saturate(sample.w);
			float3 localVelocity = fluidWeight > EPSILON_FLUID_WEIGHT ? sample.xyz / max(fluidWeight, EPSILON_FLUID_WEIGHT) : 0.0f;
			velocity += localVelocity * (remaining * weight);
			remaining *= 1.0f - weight;
			if (remaining <= 0.0f)
				return velocity;
		}
	}
	return velocity;
}

#endif
