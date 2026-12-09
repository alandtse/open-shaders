// Builds the half-resolution inputs: view depth, view normal + roughness, radiance, the closest-depth
// pyramid's base level and the world normal kept for next frame's history tests.
//
// Radiance is last frame's composited scene (CaptureCS) reprojected to this frame, so reflections
// carry the GI and specular the surfaces show on screen. Where it has no match (first frame,
// disocclusion, off last frame's screen) the lit diffuse target of this frame stands in.
//
// Each work pixel covers 2x2 full-resolution pixels. Their normals are averaged, and the spread
// between them is folded into roughness (Toksvig): a bumpy patch reflects as a slightly blurrier
// surface instead of one arbitrarily chosen normal, which is what keeps normal-mapped surfaces
// from sparkling.

#include "Common/ColorManagement.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "RadianceReflections/Common.hlsli"

Texture2D<float> SrcDepth : register(t0);
Texture2D<float4> SrcNormalRoughness : register(t1);
Texture2D<float4> SrcRadiance : register(t2);

Texture2D<float4> PrevScene : register(t3);      // work grid, linear
Texture2D<float2> MotionVectors : register(t4);  // full resolution, uv units
Texture2D<float> PrevDepth : register(t5);       // last frame's work-grid view z
Texture2D<float4> PrevNormalWS : register(t6);   // last frame's work-grid world normal
Texture2D<float3> SrcReflectance : register(t7);

RWTexture2D<float> OutDepth : register(u0);         // view z
RWTexture2D<float4> OutNormalRough : register(u1);  // xyz view normal, w roughness
RWTexture2D<float4> OutRadiance : register(u2);
RWTexture2D<float> OutHiZ : register(u3);  // closest standard depth of the 2x2 full-resolution pixels
RWTexture2D<float4> OutNormalWS : register(u4);

static const float kMaxSlope = 0.2;

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	const float2 fullUV = (dtid.xy + 0.5) * RcpWorkSize * FullUVScale;
	const float depth = SrcDepth.SampleLevel(samplerPointClamp, fullUV, 0);
	const float viewZ = SharedData::GetScreenDepth(depth);
	OutDepth[dtid.xy] = viewZ;

	// The four full-resolution pixels under this work pixel (the dynamic-resolution region maps 2:1).
	uint2 srcSize, depthSize, reflectanceSize;
	SrcNormalRoughness.GetDimensions(srcSize.x, srcSize.y);
	SrcDepth.GetDimensions(depthSize.x, depthSize.y);
	SrcReflectance.GetDimensions(reflectanceSize.x, reflectanceSize.y);
	float3 normalSum = 0;
	float glossSum = 0;
	bool reflective = false;
	float closest = 1.0;
	float quadZ[4];
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		const uint2 offset = uint2(k & 1, k >> 1);
		const float4 nr = SrcNormalRoughness.Load(int3(min(dtid.xy * 2 + offset, min(srcSize, FullSize) - 1), 0));
		normalSum += normalize(GBuffer::DecodeNormal(nr.xy));
		glossSum += nr.z;
		reflective = reflective || any(SrcReflectance.Load(int3(min(dtid.xy * 2 + offset, min(reflectanceSize, FullSize) - 1), 0)) > 0.0);
		const float d = SrcDepth.Load(int3(min(dtid.xy * 2 + offset, min(depthSize, FullSize) - 1), 0));
		closest = min(closest, FrameBuffer::ToStandardDepth(d));
		quadZ[k] = SharedData::GetScreenDepth(d);
	}
	OutHiZ[dtid.xy] = closest;
	const float len = length(normalSum) * 0.25;
	const float3 N = normalSum / max(len * 4.0, 1e-4);
	const float roughness = saturate(1.0 - glossSum * 0.25);

	// Toksvig: widen GGX alpha^2 by the normal variance the averaging removed.
	const float alpha2 = roughness * roughness * roughness * roughness;
	const float variance = saturate((1.0 - len) / max(len, 1e-3));
	const float filtered = sqrt(sqrt(saturate(alpha2 + 2.0 * variance)));

	// Sky and pixels the composite gives no reflection get roughness kSkipRoughness, which every pass skips.
	const bool sky = abs(depth - FrameBuffer::FarPlaneDepth()) < 1e-6;
	OutNormalRough[dtid.xy] = float4(N, sky || !reflective || dot(N, N) < 0.25 ? kSkipRoughness : filtered);
	const float3 nWS = dot(N, N) > 0.25 ? normalize(FrameBuffer::ViewToWorld(N, false)) : float3(0, 0, 1);
	OutNormalWS[dtid.xy] = float4(nWS, 0);

	// Decode each scene texel before averaging in linear light.
	uint2 radianceSize;
	SrcRadiance.GetDimensions(radianceSize.x, radianceSize.y);
	const uint2 radianceExtent = min(radianceSize, FullSize);
	float3 radiance = 0;
	[unroll] for (uint radianceTap = 0; radianceTap < 4u; ++radianceTap)
	{
		const uint2 tap = min(dtid.xy * 2 + uint2(radianceTap & 1u, radianceTap >> 1u), radianceExtent - 1);
		radiance += Color::SceneGammaToLinear(PreExposure::Decode(SrcRadiance.Load(int3(tap, 0)).rgb));
	}
	radiance *= 0.25;
	[branch] if (PrevSceneValid && !sky)
	{
		const float2 prevPos = ((dtid.xy + 0.5) * RcpWorkSize + MotionVectors.SampleLevel(samplerPointClamp, fullUV, 0)) * WorkSize - 0.5;
		const float3 prevWS = FrameBuffer::ViewToWorld(UVToViewPosition((dtid.xy + 0.5) * RcpWorkSize, viewZ)) + FrameBuffer::CameraPosAdjust[0].xyz - FrameBuffer::CameraPreviousPosAdjust[0].xyz;
		const float stillZ = mul(FrameBuffer::CameraPreviousViewProjUnjittered[0], float4(prevWS, 1)).w;
		float2 slope = float2(quadZ[1] - quadZ[0] + quadZ[3] - quadZ[2], quadZ[2] - quadZ[0] + quadZ[3] - quadZ[1]) / max(viewZ, 1e-3);
		slope = abs(slope) < kMaxSlope ? slope : 0.0;
		const float tolerance = max(viewZ * 0.05, 1.0);
		const int2 centre = (int2)floor(prevPos + 0.5);
		float3 sum = 0;
		float weight = 0;
		[unroll] for (uint t = 0; t < 9; ++t)
		{
			const int2 tap = centre + int2(t % 3u, t / 3u) - 1;
			[branch] if (all(tap >= 0) && all(tap < (int2)WorkSize))
			{
				const float2 d = tap - prevPos;
				const float prevZ = PrevDepth[tap];
				const float change = min(abs(prevZ - viewZ), abs(prevZ - stillZ));
				const float match = saturate(1.0 - change / (tolerance + viewZ * abs(dot(slope, d)))) * saturate((dot(PrevNormalWS[tap].xyz, nWS) - 0.5) / 0.3);
				const float w = match * exp(-2.0 * dot(d, d));
				sum += w * PrevScene[tap].rgb;
				weight += w;
			}
		}
		if (weight > 1e-4)
			radiance = sum / weight;
	}
	OutRadiance[dtid.xy] = float4(max(radiance, 0), 1);
}
