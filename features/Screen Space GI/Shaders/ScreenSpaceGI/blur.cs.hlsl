// FAST DENOISING WITH SELF-STABILIZING RECURRENT BLURS
// 	https://developer.download.nvidia.com/video/gputechconf/gtc/2020/presentations/s22699-fast-denoising-with-self-stabilizing-recurrent-blurs.pdf

#include "Common/FastMath.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/VR.hlsli"
#include "ScreenSpaceGI/common.hlsli"

Texture2D<half> srcDepth : register(t0);
Texture2D<half4> srcNormalRoughness : register(t1);
Texture2D<unorm float> srcAccumFrames : register(t2);  // maybe half-res
Texture2D<float4> srcIlY : register(t3);               // maybe half-res
Texture2D<float2> srcIlCoCg : register(t4);            // maybe half-res

RWTexture2D<unorm float> outAccumFrames : register(u0);
RWTexture2D<float4> outIlY : register(u1);
RWTexture2D<float2> outIlCoCg : register(u2);

static const float kDefaultRadius = 2.0;
static const uint kSampleCount = 4;
static const float kTexelsPerTap = 4.0;

// At radius two the four bilinear taps cover the inner 3x3 ring and eight distinct outer texels.
static const float2 kOffsets[kSampleCount] = {
	float2(1.5, 0.5), float2(-0.5, 1.5), float2(-1.5, -0.5), float2(0.5, -1.5)
};

[numthreads(8, 8, 1)] void main(const uint2 dtid : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside frame bounds
	if (any(dtid >= uint2(OUT_FRAME_DIM)))
		return;
	const float2 frameScale = FrameDim * RcpTexDim;

	float radius = BlurRadius;
#ifdef TEMPORAL_DENOISER
	float accumFrames = srcAccumFrames[dtid];
	radius = lerp(radius, kDefaultRadius, 1 / (1 + accumFrames * 255));
#endif
	const float2 sampleOffset = (radius / kDefaultRadius) * RCP_OUT_FRAME_DIM;
	const float2 halfTexel = 0.5 * RCP_OUT_FRAME_DIM;

	const float2 uv = (dtid + .5) * RCP_OUT_FRAME_DIM;
	uint eyeIndex = Stereo::GetEyeIndexFromTexCoord(uv);
	const float2 screenPos = Stereo::ConvertFromStereoUV(uv, eyeIndex);

	float depth = READ_DEPTH(srcDepth, dtid);
	float3 pos = ScreenToViewPosition(screenPos, depth, eyeIndex);
	float3 normal = GBuffer::DecodeNormal(FULLRES_LOAD(srcNormalRoughness, dtid, uv * frameScale, samplerLinearClamp).xy);

	float halfAngle = Math::HALF_PI;
#ifdef TEMPORAL_DENOISER
	halfAngle *= 1 - lerp(0, 0.8, sqrt(saturate(accumFrames * 255 / (float)MaxAccumFrames)));
#endif

	const float4 ilY = srcIlY[dtid];
	const float2 ilCoCg = srcIlCoCg[dtid];

	float4 ySum = ilY;
	float2 coCgSum = ilCoCg;
#if defined(TEMPORAL_DENOISER)
	float fSum = accumFrames;
#endif
	float wSum = 1;
	[unroll] for (uint i = 0; i < kSampleCount; i++)
	{
		float w = kTexelsPerTap;
		float2 uvSample = uv + kOffsets[i] * sampleOffset;
		float2 screenPosSample = Stereo::ConvertFromStereoUV(uvSample, eyeIndex);
		uint sampleEyeIndex = eyeIndex;

#ifdef VR
		if (any(screenPosSample < 0) || any(screenPosSample >= 1)) {
			// In VR, if the sample leaves the current eye, try the other eye for cross-eye consistency at the seam.
			// Shi, Billeter, Eisemann 2022, "Stereo-consistent screen-space ambient occlusion"
			float3 viewSamplePos = ScreenToViewPosition(screenPosSample, depth, eyeIndex);
			float3 worldSamplePos = FrameBuffer::ViewToWorld(viewSamplePos, true, eyeIndex);
			screenPosSample = FrameBuffer::ViewToUV(FrameBuffer::WorldToView(worldSamplePos, true, 1 - eyeIndex), true, 1 - eyeIndex);
			sampleEyeIndex = 1 - eyeIndex;
			uvSample = Stereo::ConvertToStereoUV(screenPosSample, sampleEyeIndex);
		}
#endif
		if (any(screenPosSample < 0) || any(screenPosSample >= 1))
			w = 0;

		uvSample = Stereo::ClampToEyeUV(clamp(uvSample, halfTexel, 1.0 - halfTexel), sampleEyeIndex, uint2(OUT_FRAME_DIM));
		float depthSample = srcDepth.SampleLevel(samplerLinearClamp, uvSample * frameScale, RES_MIP);
		float3 posSample = ScreenToViewPosition(Stereo::ConvertFromStereoUV(uvSample, sampleEyeIndex), depthSample, sampleEyeIndex);
		if (sampleEyeIndex != eyeIndex)
			posSample = FrameBuffer::WorldToView(FrameBuffer::ViewToWorld(posSample, true, sampleEyeIndex), true, eyeIndex);

		float4 normalRoughnessSample = srcNormalRoughness.SampleLevel(samplerLinearClamp, uvSample * frameScale, 0);
		float3 normalSample = GBuffer::DecodeNormal(normalRoughnessSample.xy);

		// geometry weight
		w *= saturate(1 - abs(dot(normal, posSample - pos)) * DistanceNormalisation);
		// normal weight
		w *= 1 - saturate(FastMath::acosFast4(saturate(dot(normalSample, normal))) / halfAngle);

		[flatten] if (w > 1e-8)
		{
			ySum += srcIlY.SampleLevel(samplerLinearClamp, uvSample * OUT_FRAME_SCALE, 0) * w;
			coCgSum += srcIlCoCg.SampleLevel(samplerLinearClamp, uvSample * OUT_FRAME_SCALE, 0) * w;
#if defined(TEMPORAL_DENOISER)
			fSum += srcAccumFrames.SampleLevel(samplerLinearClamp, uvSample * OUT_FRAME_SCALE, 0) * w;
#endif
			wSum += w;
		}
	}

	outIlY[dtid] = ySum / wSum;
	outIlCoCg[dtid] = coCgSum / wSum;
#if defined(TEMPORAL_DENOISER)
	outAccumFrames[dtid] = fSum / wSum;
#endif
}