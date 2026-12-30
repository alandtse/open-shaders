#ifndef RESOLVE_ILLUMINATION_HLSLI
#define RESOLVE_ILLUMINATION_HLSLI
#include "Common/RaytracedIllumination.hlsli"
#include "Common/IlluminationHit.hlsli"

namespace RaytracedIllumination
{
	Texture2D<float4> Reflected : register(t6);
	Texture2D<float4> Bounced : register(t10);
	Texture2DArray<float4> Receivers : register(t11);

	Texture2D<uint4> Controls : register(t13);

	float ScreenDepthAt(int2 pixel, float2 extent, float3 eye)
	{
		if (any(pixel < 0) || any(pixel >= int2(extent)))
			return 0;
		const float z = DepthTexture[pixel];
		if (z == FrameBuffer::FarPlaneDepth() || !(z >= 0 && z <= 1))
			return 0;
		const float2 clip = (float2(pixel) + 0.5f) / extent * float2(2, -2) + float2(-1, 1);
		const float4 world = mul(FrameBuffer::CameraViewProjInverse[0], float4(clip, z, 1));
		const float radial = abs(world.w) > EPSILON_DIVISION_FINE ? length(world.xyz / world.w - eye) : 0;
		return radial < kMaxDistance ? f16tof32(f32tof16(radial)) : 0;
	}

	float ScreenObscurance(int2 pixel, float3 ray, float3 receiver, float3 normal, float inverseRadiusSq, float2 extent, float3 eye)
	{
		static const float kHorizonBias = 0.075f;
		static const float kHalfDepthRounding = 1.0f / 2048.0f;
		const float depth = ScreenDepthAt(pixel, extent, eye);
		const float3 delta = normalize(ray) * depth - receiver;
		const float distanceSq = dot(delta, delta);
		const float height = dot(normal, delta) - depth * kHalfDepthRounding;
		const float horizon = saturate(height * rsqrt(max(distanceSq, EPSILON_LENGTH_SQ)) - kHorizonBias);
		return depth > 0 ? horizon * saturate(1.0f - distanceSq * inverseRadiusSq) : 0;
	}

	float ScreenOcclusion(int2 center, float3 position, float3 normal, float radius, float3 eye)
	{
		const float2 extent = max(1.0f, floor(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy + 0.5f));
		const float4x4 projection = FrameBuffer::CameraViewProj[0];
		const float4x4 inverseProjection = FrameBuffer::CameraViewProjInverse[0];
		static const int2 kCross[] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
		static const int2 kDiagonals[] = { int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1) };
		static const uint kRingSamples = 4;
		static const float kRadiusFraction = 0.35f;
		static const float kMaxStep = 4.0f;
		static const float kDetailStart = 0.02f;
		static const float kDetailFull = 0.2f;
		static const float kContrast = 2.0f;
		const float inverseRadiusSq = rcp(radius * radius);
		const float3 receiver = position - eye;
		// Offset the homogeneous receiver once per axis to avoid a full unprojection for every tap.
		const float2 clipStep = float2(2, -2) * dot(projection[3], float4(position, 1)) / extent;
		const float3 dx = clipStep.x * (inverseProjection._m00_m10_m20 - eye * inverseProjection._m30);
		const float3 dy = clipStep.y * (inverseProjection._m01_m11_m21 - eye * inverseProjection._m31);
		const float pixelSq = max(dot(dx, dx), dot(dy, dy));
		const int span = int(clamp(round(radius * kRadiusFraction * rsqrt(max(pixelSq, EPSILON_LENGTH_SQ))), 1, kMaxStep));
		const int2 steps = ((center.x ^ center.y) & 1) ? int2(span, 1) : int2(1, span);
		float base = 0;
		[unroll] for (uint i = 0; i < kRingSamples; ++i)
		{
			const int2 offset = kCross[i] * steps;
			base += ScreenObscurance(center + offset, receiver + dx * offset.x + dy * offset.y, receiver, normal, inverseRadiusSq, extent, eye);
		}
		base *= kContrast / kRingSamples;
		const float importance = smoothstep(kDetailStart, kDetailFull, base);
		[branch] if (importance > 0)
		{
			float detail = 0;
			[unroll] for (uint i = 0; i < kRingSamples; ++i)
			{
				const int2 offset = kDiagonals[i] * ((span + 1) >> 1);
				detail += ScreenObscurance(center + offset, receiver + dx * offset.x + dy * offset.y, receiver, normal, inverseRadiusSq, extent, eye);
			}
			base = lerp(base, detail * (kContrast / kRingSamples), 0.5f * importance);
		}
		return saturate(base);
	}

	struct Lighting
	{
		float3 diffuse;
		float occlusion;
		float4 specular;
	};

	Lighting Resolve(uint2 pixel, float3 normal, float gloss, float rasterDistance, bool gatherSpecular)
	{
		Lighting result = (Lighting)0;
		const int2 center = int2(pixel);
		const float depth = Receivers.Load(int4(center, kRadiance, 0)).a + Receivers.Load(int4(center, kWater, 0)).z;
		if (!IlluminationReceiver::Matches(rasterDistance, depth) || !any(Receivers.Load(int4(center, kSurface, 0)).xyz != 0))
			return result;

		const float distanceToEye = depth;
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
		const uint missing = (indirect.r < 0 ? kHitGI : 0u) | (indirect.a < 0 ? kHitAO : 0u) |
		                     (missingSpecular ? kHitReflection : 0u);
		static const float kMinSupport = 0.25f;
		static const uint kInnerTaps = 8u, kWideTaps = 24u;
		static const int2 kRecovery[kWideTaps] = {
			int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
			int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1),
			int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2),
			int2(-2, -1), int2(-2, 1), int2(2, -1), int2(2, 1),
			int2(-1, -2), int2(1, -2), int2(-1, 2), int2(1, 2),
			int2(-2, -2), int2(2, -2), int2(-2, 2), int2(2, 2)
		};
		const uint wide = Controls[uint2(0, 0)].w & missing;
		const uint count = wide ? kWideTaps : kInnerTaps;
		uint search = missing;
		[loop] for (uint i = 0; i < count; ++i)
		{
			if (i == kInnerTaps) {
				search = wide & ((diffuseWeights.x < kMinSupport ? kHitGI : 0u) |
					(diffuseWeights.y < kMinSupport ? kHitAO : 0u) |
					(specularSum <= EPSILON_WEIGHT_SUM ? kHitReflection : 0u));
				if (!search)
					break;
			}
			const int2 tap = center + kRecovery[i];
			const float distanceToTap = Receivers.Load(int4(tap, kRadiance, 0)).a + Receivers.Load(int4(tap, kWater, 0)).z;
			if (distanceToTap <= 0 || abs(distanceToEye - distanceToTap) >= depthWidth)
				continue;
			const float4 surface = Receivers.Load(int4(tap, kSurface, 0));
			if (surface.w == kMismatchedMaterial || !any(surface.xyz != 0))
				continue;
			const float2 delta = float2(kRecovery[i]);
			const float r2 = dot(delta, delta);
			const float alignment = saturate(dot(normal, surface.xyz));
			const float w = saturate(1.0f - abs(distanceToEye - distanceToTap) / depthWidth) *
				pow(alignment, kNormalPower) * exp2(-r2 * (wide ? 0.5f : 1.0f));
			[branch] if (search & (kHitGI | kHitAO)) {
				const float4 bounce = Bounced.Load(int3(tap, 0));
				const float2 support = float2((search & kHitGI) && bounce.r >= 0 ? w : 0, (search & kHitAO) && bounce.a >= 0 ? w : 0);
				diffuse += support.xxxy * bounce;
				diffuseWeights += support;
			}
			const float glossDelta = abs(gloss - surface.w);
			[branch] if (!(search & kHitReflection) || surface.w < 0 || alignment <= kSpecularNormalLimit || glossDelta >= kSpecularGlossLimit)
				continue;
			const float4 reflection = Reflected.Load(int3(tap, 0));
			const bool compatible = reflection.a >= 0 && reflection.a <= 1;
			const float s = compatible ? w * exp2(-kMirrorFalloff * gloss * r2 - kGlossFalloff * glossDelta) : 0;
			specular += s * reflection;
			specularSum += s;
		}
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
