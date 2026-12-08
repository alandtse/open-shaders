// Builds the half-resolution inputs: view depth + view normal, the slope of the depth across the
// screen, and lit radiance (mip 0) with surface coverage in alpha. Sky gets kSkyViewZ and zero coverage.
// The radiance leaves out the share of the game's ambient term that does not bounce: indoors it
// stands in for bounced light, and under Replace Ambient the composite removes it from the scene.
// Last frame's indirect light times albedo is added on top, so light keeps bouncing over frames;
// it is reprojected only from texels at this surface's depth and facing (the resolve's test), so it
// never leaks across disocclusions or creases; an uncovered pixel takes it from the same surface beside it.
// It also writes the albedo of each surface, weighted toward ground that faces the sky; its mip chain
// averages to the screen-wide albedo the albedo map falls back to (AlbedoMapCS).
// The radiance's mips are built afterwards by DownsampleCS, the albedo's by the runtime.

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "RadianceCascades/Common.hlsli"

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif
#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t7
#	define SKYLIGHTING_COVERAGE_REGISTER t9
#	define SKYLIGHTING_ZENITH_REGISTER t10
#	include "Skylighting/Skylighting.hlsli"
#endif

Texture2D<float> SrcDepth : register(t0);
Texture2D<float4> SrcNormalRoughness : register(t1);
Texture2D<float4> SrcRadiance : register(t2);
Texture2D<float4> SrcAlbedo : register(t3);
Texture2D<float4> SrcMasks : register(t4);         // z: luminance of the ambient term in the lit target
Texture2D<float4> PrevIrradiance : register(t5);   // last frame's resolved indirect light, work grid
Texture2D<float2> MotionVectors : register(t6);    // full resolution, uv units
Texture2D<float4> PrevDepthNormal : register(t8);  // last frame's work-grid view z and normal

RWTexture2D<float4> OutDepthNormal : register(u0);  // x: view z, yzw: view normal
RWTexture2D<float4> OutRadiance : register(u1);
RWTexture2D<float2> OutDepthSlope : register(u2);    // change of 1 / view z per work pixel in x and y, relative to its value
RWTexture2D<float4> OutGroundAlbedo : register(u3);  // rgb: linear albedo times a, a: weight; left unbound when not measured

static const float kMaxSlope = 0.1;

float3 AmbientColor(float3 normalWS, float3 positionMS)
{
	float3 ambient = Color::Ambient(max(0, SharedData::GetAmbient(normalWS)));
#if defined(IBL)
	[branch] if ((EnvFlags & kEnvIBL) != 0 && SharedData::iblSettings.EnableIBL)
	{
		float visibility = 1.0;
#	if defined(SKYLIGHTING)
		[branch] if ((EnvFlags & kEnvSkylighting) != 0)
			visibility = Skylighting::EvaluateDiffuse(Skylighting::Sample(positionMS, normalWS), normalWS, Skylighting::GetFadeOutFactor(positionMS));
		ambient = ImageBasedLighting::GetDiffuseIBLOccluded(ambient, -normalWS, visibility, positionMS);
#	else
		ambient = ImageBasedLighting::GetDiffuseIBL(ambient, -normalWS, positionMS);
#	endif
	}
#endif
	return ambient;
}

// How well last frame's work pixel tap matches this one for the bounce: inside the grid, at its depth
// (or where its world position was last frame) and facing the same way, as ResolveCS's history.
// The tolerance includes the depth change the surface's slope gives over the distance to the tap.
float BounceMatch(int2 tap, float viewZ, float stillZ, float3 N, float tolerance)
{
	float match = 0;
	[branch] if (all(tap >= 0) && all(tap < (int2)WorkSize))
	{
		const float4 prevDN = PrevDepthNormal[tap];
		match = saturate(1.0 - min(abs(prevDN.x - viewZ), abs(prevDN.x - stillZ)) / tolerance) * saturate((dot(prevDN.yzw, N) - 0.5) / 0.3);
	}
	return match;
}

float InverseViewZ(int2 workPixel)
{
	const float depth = SrcDepth[WorkToFullPixel((uint2)clamp(workPixel, 0, (int2)WorkSize - 1))];
	return abs(depth - FrameBuffer::FarPlaneDepth()) > 1e-6 ? 1.0 / SharedData::GetScreenDepth(depth) : 0.0;
}

float RelativeSlope(float centre, float before, float after)
{
	const float forward = after - centre;
	const float backward = centre - before;
	const float slope = (abs(forward) < abs(backward) ? forward : backward) / centre;
	return abs(slope) < kMaxSlope ? slope : 0.0;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	float2 uv = (dtid.xy + 0.5) * RcpWorkSize;
	float2 fullUV = uv * FullUVScale;
	fullUV = min(fullUV, FullUVScale * (1.0 - 0.5 / FullSize));

	const uint2 fullPixel = WorkToFullPixel(dtid.xy);
	const int2 workPixel = (int2)dtid.xy;

	float depth = SrcDepth[fullPixel];
	float3 normal = normalize(GBuffer::DecodeNormal(SrcNormalRoughness[fullPixel].xy));

	if (abs(depth - FrameBuffer::FarPlaneDepth()) <= 1e-6) {
		OutDepthNormal[dtid.xy] = float4(kSkyViewZ, normal);
		OutRadiance[dtid.xy] = 0;
		OutDepthSlope[dtid.xy] = 0;
		OutGroundAlbedo[dtid.xy] = 0;
		return;
	}

	const float viewZ = SharedData::GetScreenDepth(depth);
	const float2 slope = float2(
		RelativeSlope(1.0 / viewZ, InverseViewZ(workPixel + int2(-1, 0)), InverseViewZ(workPixel + int2(1, 0))),
		RelativeSlope(1.0 / viewZ, InverseViewZ(workPixel + int2(0, -1)), InverseViewZ(workPixel + int2(0, 1))));
	const float2 planeGradient = slope / (NDCToViewMul * RcpWorkSize);
	const float3 geometricNormal = -normalize(float3(planeGradient, 1.0 - dot(planeGradient, NDCToViewMul * uv + NDCToViewAdd)));
	const float3 workNormal = dot(geometricNormal, normal) > 0.5 ? geometricNormal : normal;
	OutDepthNormal[dtid.xy] = float4(viewZ, workNormal);
	OutDepthSlope[dtid.xy] = slope;

	// The first-person body and weapon are not part of the world: they neither light it nor colour its bounce.
	if (viewZ < kFirstPersonDepth) {
		OutRadiance[dtid.xy] = 0;
		OutGroundAlbedo[dtid.xy] = 0;
		return;
	}

	float4 surface = abs(SrcDepth.GatherRed(samplerPointClamp, fullUV) - FrameBuffer::FarPlaneDepth()) > 1e-6;
	const float4 depthTaps = SharedData::GetScreenDepths(SrcDepth.GatherRed(samplerPointClamp, fullUV));
	surface *= (float4)(depthTaps >= kFirstPersonDepth) * (float4)(abs(depthTaps - viewZ) <= max(viewZ * 0.05, 1.0));
	const float4 red = SrcRadiance.GatherRed(samplerPointClamp, fullUV);
	const float4 green = SrcRadiance.GatherGreen(samplerPointClamp, fullUV);
	const float4 blue = SrcRadiance.GatherBlue(samplerPointClamp, fullUV);
	float3 scene = 0;
	[branch] if (AmbientBounce < 1.0)
	{
		const float3 ambientLight = AmbientColor(normalize(FrameBuffer::ViewToWorld(normal, false)), FrameBuffer::ViewToWorld(WorkToViewPosition(dtid.xy + 0.5, viewZ)));
		const float4 albedoRed = SrcAlbedo.GatherRed(samplerPointClamp, fullUV);
		const float4 albedoGreen = SrcAlbedo.GatherGreen(samplerPointClamp, fullUV);
		const float4 albedoBlue = SrcAlbedo.GatherBlue(samplerPointClamp, fullUV);
		const float4 ambientLuminance = SrcMasks.GatherBlue(samplerPointClamp, fullUV);
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const float3 encoded = PreExposure::Decode(float3(red[k], green[k], blue[k]));
			const float3 lit = ENABLE_LL ? Color::SceneGammaToLinear(encoded) : encoded;
			float3 ambient = Color::RGBToYCoCg(ambientLight * float3(albedoRed[k], albedoGreen[k], albedoBlue[k]));
			ambient.x = ambientLuminance[k];
			ambient = max(0, Color::YCoCgToRGB(ambient));
			const float3 ratio = ambient > 0 ? lit / ambient : 1.0;
			ambient *= min(1.0, min(ratio.x, min(ratio.y, ratio.z)));
			scene += surface[k] * (lit - ambient * (1.0 - AmbientBounce));
		}
	}
	else
	{
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const float3 encoded = PreExposure::Decode(float3(red[k], green[k], blue[k]));
			scene += surface[k] * (ENABLE_LL ? Color::SceneGammaToLinear(encoded) : encoded);
		}
	}
	// The lit diffuse target is pre-exposed and in scene encoding; the cascades work in linear light.
	float3 radiance = ColorManagement::SceneToLinear(scene / max(dot(surface, 1.0), 1.0));
	[branch] if (MultiBounce > 0)
	{
		const float2 prevUV = uv + MotionVectors[fullPixel];
		const float2 prevPos = prevUV * WorkSize - 0.5;
		if (all(prevPos > -2.0) && all(prevPos < WorkSize + 1.0)) {
			const float3 prevWS = FrameBuffer::ViewToWorld(WorkToViewPosition(dtid.xy + 0.5, viewZ)) + FrameBuffer::CameraPosAdjust[0].xyz - FrameBuffer::CameraPreviousPosAdjust[0].xyz;
			const float stillZ = mul(FrameBuffer::CameraPreviousViewProjUnjittered[0], float4(prevWS, 1)).w;
			const float tolerance = max(viewZ * 0.05, 1.0);
			const int2 base = (int2)floor(prevPos);
			const float2 f = prevPos - base;
			float3 bounce = 0;
			float weight = 0;
			[unroll] for (uint k = 0; k < 4; ++k)
			{
				const int2 tap = base + int2(k & 1, k >> 1);
				const float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y) * BounceMatch(tap, viewZ, stillZ, workNormal, tolerance + viewZ * abs(dot(slope, tap - prevPos)));
				bounce += w * PrevIrradiance[tap].rgb;
				weight += w;
			}
			// Uncovered this frame: take the indirect light of the same surface beside it (as ResolveCS).
			[branch] if (weight <= 1e-3)
			{
				const int2 centre = (int2)floor(prevPos + 0.5);
				[loop] for (uint k = 0; k < 25; ++k)
				{
					const int2 offset = (int2)uint2(k % 5u, k / 5u) - 2;
					const int2 tap = centre + offset;
					const float w = BounceMatch(tap, viewZ, stillZ, workNormal, tolerance + viewZ * abs(dot(slope, tap - prevPos))) * rcp(1.0 + dot(offset, offset));
					[branch] if (w > 0)
					{
						bounce += w * PrevIrradiance[tap].rgb;
						weight += w;
					}
				}
			}
			const float3 albedo = ColorManagement::SceneToLinear(SrcAlbedo[fullPixel].rgb / Color::PBRLightingScale);
			if (weight > 1e-3)
				radiance += max(bounce / weight, 0) * albedo * MultiBounce;
		}
	}
	const float coverage = dot(surface, float4(0.25, 0.25, 0.25, 0.25));
	if (any(isnan(radiance)) || any(isinf(radiance)))
		radiance = 0;
	OutRadiance[dtid.xy] = float4(min(max(radiance, 0), 65504.0) * coverage, coverage);

	const float upward = saturate(FrameBuffer::ViewToWorld(normal, false).z);
	const float groundWeight = 0.1 + upward * upward;
	OutGroundAlbedo[dtid.xy] = float4(ColorManagement::SceneToLinear(SrcAlbedo[fullPixel].rgb / Color::PBRLightingScale) * groundWeight, groundWeight);
}
