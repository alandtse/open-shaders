#ifndef RESOLVE_ILLUMINATION_HLSLI
#define RESOLVE_ILLUMINATION_HLSLI
#include "Common/RaytracedIllumination.hlsli"

namespace RaytracedIllumination
{
	Texture2D<float4> Reflected : register(t6);
	Texture2D<float4> Bounced : register(t10);
	Texture2DArray<float4> Receivers : register(t11);

	struct Lighting
	{
		float3 diffuse;
		float occlusion;
		float4 specular;
	};

	Lighting Resolve(uint2 pixel, float3 normal, float gloss, float distanceToEye, bool gatherSpecular)
	{
		Lighting result = (Lighting)0;
		const int2 center = int2(pixel);
		const float depth = Receivers.Load(int4(center, kRadiance, 0)).a + Receivers.Load(int4(center, kWater, 0)).z;
		if (!IlluminationReceiver::Matches(distanceToEye, depth))
			return result;

		// Respect each filter's kernel. Only unresolved channels need the spatial fallback.
		const float4 indirect = Bounced.Load(int3(center, 0));
		const float4 reflected = gatherSpecular ? Reflected.Load(int3(center, 0)) : 0;
		const bool missingSpecular = reflected.a < 0;
		if (indirect.r >= 0)
			result.diffuse = indirect.rgb;
		result.occlusion = saturate(indirect.a);
		if (reflected.a >= 0 && reflected.a <= 1)
			result.specular = reflected;
		[branch] if (indirect.r >= 0 && indirect.a >= 0 && !missingSpecular) return result;

		static const float kNormalPower = 12.0f;
		static const float kSpecularNormalLimit = 0.85f;
		static const float kSpecularGlossLimit = 0.15f;
		static const float kMirrorFalloff = 3.0f;
		static const float kGlossFalloff = 10.0f;
		const float depthWidth = IlluminationReceiver::Window(distanceToEye, IlluminationReceiver::kSpatialTolerance);
		float4 diffuse = 0;
		float4 specular = 0;
		float2 diffuseWeights = 0;
		float specularSum = 0;
		[loop] for (int y = -1; y <= 1; ++y)
		{
			[unroll] for (int x = -1; x <= 1; ++x)
			{
				const int2 tap = center + int2(x, y);
				const float distanceToTap = Receivers.Load(int4(tap, kRadiance, 0)).a + Receivers.Load(int4(tap, kWater, 0)).z;
				if (distanceToTap <= 0 || abs(distanceToEye - distanceToTap) >= depthWidth)
					continue;
				const float4 surface = Receivers.Load(int4(tap, kSurface, 0));
				const float2 delta = float2(center - tap);
				const float r2 = dot(delta, delta);
				const float alignment = saturate(dot(normal, surface.xyz));
				const float w = saturate(1.0f - abs(distanceToEye - distanceToTap) / depthWidth) *
				                pow(alignment, kNormalPower) * exp2(-r2);
				const float4 bounce = Bounced.Load(int3(tap, 0));
				// Missing GI and AO samples can differ even when they share the same texture.
				const float2 support = float2(bounce.r < 0 ? 0 : w, bounce.a < 0 ? 0 : w);
				diffuse += support.xxxy * bounce;
				diffuseWeights += support;
				[branch] if (!missingSpecular || surface.w < 0) continue;
				const float4 reflection = Reflected.Load(int3(tap, 0));
				const float glossDelta = abs(gloss - surface.w);
				const bool compatible = reflection.a >= 0 && reflection.a <= 1 &&
				                        alignment > kSpecularNormalLimit && glossDelta < kSpecularGlossLimit;
				const float s = compatible ? w * exp2(-kMirrorFalloff * gloss * r2 - kGlossFalloff * glossDelta) : 0;
				specular += s * reflection;
				specularSum += s;
			}
		}
		static const float kMinSupport = 0.25f;
		diffuse /= max(kMinSupport, diffuseWeights.xxxy);
		if (indirect.r < 0)
			result.diffuse = diffuse.rgb;
		if (indirect.a < 0)
			result.occlusion = saturate(diffuse.a);
		if (missingSpecular)
			result.specular = specular / max(EPSILON_WEIGHT_SUM, specularSum);
		return result;
	}
}
#endif
