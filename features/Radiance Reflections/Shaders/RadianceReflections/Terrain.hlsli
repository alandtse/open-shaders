#ifndef RR_TERRAIN_HLSLI
#define RR_TERRAIN_HLSLI
#include "Common/ReflectionTerrain.hlsli"
Texture2D<float> TerrainHeight : register(t13);
Texture2D<float4> TerrainAlbedo : register(t15);
Texture2D<float> TerrainBounds : register(t19);
#define TERRAIN_SHADOW_REGISTER t14
#include "TerrainShadows/TerrainShadows.hlsli"
Texture3D<float> SunVisibilityProbes : register(t18);
#if defined(PHYSICAL_SKY)
Texture2D<float4> SunTransmittance : register(t61);
#endif

float4 TerrainReflection(float3 P, float3 N, float3 R, float roughness, out float hitT)
{
	hitT = 0;
	if (!(TerrainFlags & 1u) || roughness >= TerrainRoughness || TerrainStrength <= 0)
		return 0;
	float3 d = TerrainRayDirectionWS(R);
	float3 origin = TerrainRayOriginMS(P, N) + FrameBuffer::CameraPosAdjust[0].xyz;
	const bool useBounds = ReflectionTerrainBoundsReady(TerrainHeight, TerrainBounds, (TerrainFlags & 64u) != 0u);
	[branch] if (useBounds) hitT = TraceReflectionTerrainBounded(TerrainHeight, TerrainBounds, samplerLinearClamp, origin, d, TerrainDistance, TerrainSteps);
	else hitT = TraceReflectionTerrain(TerrainHeight, samplerLinearClamp, origin, d, TerrainDistance, TerrainSteps);
	if (hitT <= 8.0)
		return 0;
	float3 hit = origin + d * hitT;
	float3 normal = ReflectionTerrainNormal(TerrainHeight, samplerLinearClamp, hit.xy, max(1.0, hitT * roughness * roughness));
	float confidence = saturate(-dot(normal, d) * 4) * (1 - smoothstep(0.8, 1.0, hitT / TerrainDistance)) * (1 - smoothstep(TerrainRoughness * 0.7, TerrainRoughness, roughness)) * TerrainStrength;
	float3 albedo = (TerrainFlags & 4u) ? ReflectionTerrainAlbedo(TerrainAlbedo, hit.xy, AlbedoOrigin, FarBounce) : ColorManagement::SceneToLinear(FarBounce.xxx);
	float shadow = (TerrainFlags & 2u) ? TerrainShadows::GetTerrainShadow(hit + normal * 32, samplerLinearClamp) : 1;
	const float3 pos = hit - FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 shaded = ShadeReflectionTerrain(normal, albedo, shadow, pos, TerrainFlags, SunVisibilityProbes, samplerLinearClamp
#if defined(PHYSICAL_SKY)
		,
		SunTransmittance
#endif
	);
	return float4(shaded * confidence, confidence);
}
#endif
