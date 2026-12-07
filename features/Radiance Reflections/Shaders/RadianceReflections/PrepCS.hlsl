// Builds the half-resolution inputs: view depth, view normal + roughness, and radiance (mip 0).
// The radiance mips the trace reads for rough surfaces are built afterwards (DownsampleCS).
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

RWTexture2D<float> OutDepth : register(u0);         // view z
RWTexture2D<float4> OutNormalRough : register(u1);  // xyz view normal, w roughness
RWTexture2D<float4> OutRadiance : register(u2);
RWTexture2D<float2> OutMoments : register(u3);      // view z, view z^2; mip 0 of the depth moments

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	const float2 fullUV = (dtid.xy + 0.5) * RcpWorkSize * FullUVScale;
	const float depth = SrcDepth.SampleLevel(samplerPointClamp, fullUV, 0);
	const float viewZ = SharedData::GetScreenDepth(depth);
	OutDepth[dtid.xy] = viewZ;
	OutMoments[dtid.xy] = float2(viewZ, viewZ * viewZ);

	// The four full-resolution pixels under this work pixel (the dynamic-resolution region maps 2:1).
	uint2 srcSize;
	SrcNormalRoughness.GetDimensions(srcSize.x, srcSize.y);
	float3 normalSum = 0;
	float glossSum = 0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		const float4 nr = SrcNormalRoughness.Load(int3(min(dtid.xy * 2 + uint2(k & 1, k >> 1), min(srcSize, FullSize) - 1), 0));
		normalSum += normalize(GBuffer::DecodeNormal(nr.xy));
		glossSum += nr.z;
	}
	const float len = length(normalSum) * 0.25;
	const float3 N = normalSum / max(len * 4.0, 1e-4);
	const float roughness = 1.0 - glossSum * 0.25;

	// Toksvig: widen GGX alpha^2 by the normal variance the averaging removed.
	const float alpha2 = roughness * roughness * roughness * roughness;
	const float variance = saturate((1.0 - len) / max(len, 1e-3));
	const float filtered = sqrt(sqrt(saturate(alpha2 + 2.0 * variance)));

	// Sky pixels are marked fully rough so the trace skips them.
	const bool sky = abs(depth - FrameBuffer::FarPlaneDepth()) < 1e-6;
	OutNormalRough[dtid.xy] = float4(N, sky ? 1.0 : filtered);

	// The lit diffuse target is pre-exposed and in scene encoding; reflections are composited in linear light.
	float3 radiance = ColorManagement::SceneToLinear(PreExposure::Decode(SrcRadiance.SampleLevel(samplerLinearClamp, fullUV, 0).rgb));
	[branch] if (PrevSceneValid && !sky)
	{
		const float2 prevUV = (dtid.xy + 0.5) * RcpWorkSize + MotionVectors.SampleLevel(samplerPointClamp, fullUV, 0);
		if (all(prevUV > 0) && all(prevUV < 1)) {
			const float prevZ = PrevDepth.SampleLevel(samplerPointClamp, WorkToTexUV(prevUV), 0);
			if (abs(prevZ - viewZ) < max(viewZ * 0.05, 1.0))
				{
				float3 reflected = max(0, PrevScene.SampleLevel(samplerLinearClamp, WorkToTexUV(prevUV), 0).rgb);
				reflected *= min(1.0, 32.0 / max(max(reflected.r, reflected.g), max(reflected.b, 1e-4)));
				radiance = lerp(radiance, reflected, 0.90);
			}
		}
	}
	OutRadiance[dtid.xy] = float4(max(radiance, 0), 1);
}
