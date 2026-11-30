#include "Common/ReverseZ.hlsli"
#include "NRD/Eye.hlsli"
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Copyright (C) 2016-2021, Intel Corporation
//
// SPDX-License-Identifier: MIT
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// XeGTAO is based on GTAO/GTSO "Jimenez et al. / Practical Real-Time Strategies for Accurate Indirect Occlusion",
// https://www.activision.com/cdn/research/Practical_Real_Time_Strategies_for_Accurate_Indirect_Occlusion_NEW%20VERSION_COLOR.pdf
//
// Implementation:  Filip Strugar (filip.strugar@intel.com), Steve Mccalla <stephen.mccalla@intel.com>         (\_/)
// Version:         (see XeGTAO.h)                                                                            (='.'=)
// Details:         https://github.com/GameTechDev/XeGTAO                                                     (")_(")
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// with additional edits by FiveLimbedCat/ProfJack
//
// More references:
//
// Screen Space Indirect Lighting with Visibility Bitmask
//  https://arxiv.org/abs/2301.11376
//
// Exploring Raytraced Future in Metro Exodus
//  https://developer.download.nvidia.com/video/gputechconf/gtc/2019/presentation/s9985-exploring-ray-traced-future-in-metro-exodus.pdf
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// New version is based on SSRT 3
// https://github.com/cdrinmatane/SSRT3
//
// MIT License
//
// Copyright (c) 2024 CDRIN
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include "Common/FastMath.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/Math.hlsli"
#include "NRD/NRDReblurSH.hlsli"
#include "NRD/OpenShadersRadiance.hlsli"
#include "ScreenSpaceGI/common.hlsli"
#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif

Texture2D<float> srcWorkingDepth : register(t0);
Texture2D<float4> srcMasks : register(t1);
Texture2D<float3> srcRadiance : register(t2);
Texture2D<unorm float2> srcNoise : register(t3);
#if defined(DYNAMIC_CUBEMAPS)
TextureCube<float3> EnvTexture : register(t4);
TextureCube<float3> ReflectionCubemap : register(t5);
#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_PROBE_REGISTER t6
#		define SKYLIGHTING_COVERAGE_REGISTER t18
#		define SKYLIGHTING_ZENITH_REGISTER t19
#		include "Skylighting/Skylighting.hlsli"
#	endif
#endif
Texture2D<float2> srcNormal : register(t8);

RWTexture2D<float4> outRadianceHitDist : register(u0);
#ifdef SSGI_SH
RWTexture2D<float4> outSH1 : register(u2);
#endif

static const float DenoiserMaxExposedLuminance = 16.0;

float3 ClampDenoiserRadiance(float3 radiance)
{
	const float maxLuminance = DenoiserMaxExposedLuminance;
	const float luminance = Color::RGBToLuminance(radiance);
	return luminance > maxLuminance ? radiance * (maxLuminance / luminance) : radiance;
}

static const float SSGI_NORMAL_BIAS = 0.01;
static const uint SSGI_MAX_RAY = 32;
#ifndef SSGI_SLICES
#	define SSGI_SLICES 1
#endif
static const uint SSGI_ROTATION_COUNT = SSGI_SLICES;
static const float SSGI_EXP_FACTOR = 2.0;
static const float SSGI_FALLBACK_POWER = 1.0;
static const float SSGI_FALLBACK_MIP = 5.0;
static const float SSGI_MAX_RADIANCE_MIP = 4.0;
static const float SSGI_SKIN_FALLBACK_AO_SCALE = 0.5;

bool IsSkinPixel(uint2 pxCoord)
{
	const float2 mask = srcMasks[pxCoord].xy;
	return mask.x > 0.0 && mask.y < 1.5;
}

// sin/cos of the positive bit-center offsets from the projected receiver normal.
// The negative half is mirrored, reducing the table and avoiding per-bit sincos.
static const float2 SSGI_BIT_SIN_COS[SSGI_MAX_RAY / 2] = {
	float2(0.9987954562, 0.0490676743),
	float2(0.9891765100, 0.1467304745),
	float2(0.9700312532, 0.2429801799),
	float2(0.9415440652, 0.3368898534),
	float2(0.9039892931, 0.4275550934),
	float2(0.8577286100, 0.5141027442),
	float2(0.8032075315, 0.5956993045),
	float2(0.7409511254, 0.6715589548),
	float2(0.6715589548, 0.7409511254),
	float2(0.5956993045, 0.8032075315),
	float2(0.5141027442, 0.8577286100),
	float2(0.4275550934, 0.9039892931),
	float2(0.3368898534, 0.9415440652),
	float2(0.2429801799, 0.9700312532),
	float2(0.1467304745, 0.9891765100),
	float2(0.0490676743, 0.9987954562)
};

// Engine-specific screen & temporal noise loader
float2 SpatioTemporalNoise(uint2 pixCoord, uint temporalIndex)  // without TAA, temporalIndex is always 0
{
	// noise texture from https://github.com/electronicarts/fastnoise
	// 128x128x64
	uint2 noiseCoord = (pixCoord % 128) + uint2(0, (temporalIndex % 64) * 128);
	return srcNoise.Load(uint3(noiseCoord, 0));
}

uint ComputeOccludedBitfield(float minHorizon, float maxHorizon, inout uint globalOccludedBitfield)
{
	// A bit represents the midpoint of its angular bin; the interval is half-open.
	uint startHorizonInt = (uint)clamp(ceil(saturate(minHorizon) * SSGI_MAX_RAY - 0.5), 0.0, (float)SSGI_MAX_RAY);
	uint endHorizonInt = (uint)clamp(ceil(saturate(maxHorizon) * SSGI_MAX_RAY - 0.5), 0.0, (float)SSGI_MAX_RAY);
	uint angleHorizonInt = max(endHorizonInt, startHorizonInt) - startHorizonInt;

	if (angleHorizonInt == 0)
		return 0;

	uint angleHorizonBitfield = 0xFFFFFFFFu;
	if (angleHorizonInt < SSGI_MAX_RAY)
		angleHorizonBitfield = (1u << angleHorizonInt) - 1u;
	uint currentOccludedBitfield = angleHorizonBitfield << startHorizonInt;
	currentOccludedBitfield &= ~globalOccludedBitfield;
	globalOccludedBitfield |= currentOccludedBitfield;
	return currentOccludedBitfield;
}

// Integrate the newly covered angular zones using the spherical Jacobian for
// a view-axis slice. RotationCount uniformly samples plane azimuth over PI;
// Lambert's 1/PI therefore cancels the azimuthal Monte Carlo factor. The
// returned value is diffuse illumination divided by PI, ready for one albedo
// multiplication at composite time.
void IntegrateBitfield(
	uint bitfield,
	float3 projectedNormal, float3 projectedNormalTangent,
	float projectedNormalLength, float projectedNormalSin, float projectedNormalCos,
	float3 sourceNormal, bool requireSourceFacing,
	out float scalarWeight, out float3 directionWeight)
{
	scalarWeight = 0;
	directionWeight = 0;

	const float bitAngle = Math::PI / float(SSGI_MAX_RAY);
	// Midpoint integration of cos(theta) * |sin(theta)| over all bins yields
	// bitAngle / sin(bitAngle). Using sin(bitAngle) is the corresponding analytic
	// finite-bin normalization, so a constant-radiance white furnace returns 1.
	const float normalizedBitMeasure = sin(bitAngle);
	// Newly covered hit bits never overlap, so sparse iteration caps all hit
	// integration work across the ray march at 32 iterations per slice.
	[loop] while (bitfield != 0)
	{
		uint bit = (uint)firstbitlow(bitfield);
		bitfield &= bitfield - 1u;

		uint mirroredBit = bit < SSGI_MAX_RAY / 2 ? bit : SSGI_MAX_RAY - 1 - bit;
		float2 bitSinCos = SSGI_BIT_SIN_COS[mirroredBit];
		float bitSin = bit < SSGI_MAX_RAY / 2 ? bitSinCos.x : -bitSinCos.x;
		float bitCos = bitSinCos.y;

		float3 direction = projectedNormal * bitCos + projectedNormalTangent * bitSin;
		// Outgoing Lambertian radiance is angle-independent over the source's
		// front hemisphere. Gate the back hemisphere, but do not multiply by a
		// second source cosine.
		if (requireSourceFacing && dot(sourceNormal, -direction) <= 0.0)
			continue;

		float sineFromView = bitSin * projectedNormalCos + bitCos * projectedNormalSin;
		float weight = projectedNormalLength * bitCos * abs(sineFromView) * normalizedBitMeasure;

		scalarWeight += weight;
		directionWeight += direction * weight;
	}
}

#if defined(DYNAMIC_CUBEMAPS)
float GetDiffuseFallbackVisibility(float3 worldPos, float3 worldNormal)
{
	float visibility = 1.0;
#	if defined(SKYLIGHTING)
	if (!SharedData::InInterior) {
		const float fadeOutFactor = Skylighting::GetFadeOutFactor(worldPos);
		const sh2 skylightingSH = Skylighting::Sample(worldPos, worldNormal);
		visibility = Skylighting::EvaluateDiffuse(skylightingSH, worldNormal, fadeOutFactor);
	}
#	endif
	return visibility;
}

float3 SampleDiffuseFallbackCubemap(float3 worldPos, float3 worldDir, float3 iblRatio, float skylightingDiffuse)
{
	float3 radiance = 0.0;
#	if defined(IBL)
	if (SharedData::iblSettings.EnableIBL) {
		const float3 envSample = Color::IrradianceToLinear(EnvTexture.SampleLevel(samplerLinearClamp, worldDir, SSGI_FALLBACK_MIP));
		float3 envColor = 0.0;
		if (SharedData::iblSettings.DALCMode >= 2) {
			const float envLum = Color::RGBToLuminance(Color::IrradianceToLinear(EnvTexture.SampleLevel(samplerLinearClamp, worldDir, 15)));
			const float3 dalc = Color::Ambient(max(0, SharedData::GetAmbient(worldDir)));
			// Match the decoded cubemap luminance reference with the linear DALC target.
			envColor = (Color::RGBToLuminance(envSample) / max(envLum, 0.001)) * Color::IrradianceToLinear(dalc * SharedData::iblSettings.DALCAmount);
		} else {
			envColor = Color::Saturation(envSample, SharedData::iblSettings.EnvIBLSaturation) * iblRatio * SharedData::iblSettings.EnvIBLScale;
		}
		radiance = envColor;
		if (!SharedData::InInterior) {
			const float3 skySample = Color::IrradianceToLinear(ReflectionCubemap.SampleLevel(samplerLinearClamp, worldDir, SSGI_FALLBACK_MIP));
			float3 skyColor = Color::Saturation(skySample, SharedData::iblSettings.SkyIBLSaturation) * SharedData::iblSettings.SkyIBLScale;
#		if defined(SKYLIGHTING)
			skyColor *= skylightingDiffuse;
			if (SharedData::iblSettings.DALCMode == 3)
				envColor *= skylightingDiffuse;
#		endif
			// Like the donor, fade from local environment plus sky to native reflections
			// alone at distance. Keep this SSGI-specific rather than alter forward IBL.
			const float fade = EnableReflectionFallback != 0 ? saturate(length(worldPos) / max(ReflectionFallbackDistance, 1.0)) : 0.0;
			radiance = lerp(envColor + skyColor, skyColor, fade);
		}
	} else
#	endif
	{
		// IBL may be disabled by the current scene or Effects 11. Preserve native DALC fallback.
		const float3 directionalAmbient = Color::Ambient(max(0, SharedData::GetAmbient(worldDir)));
		radiance = Color::IrradianceToLinear(directionalAmbient) * skylightingDiffuse;
	}
	return radiance;
}
#endif

void CalculateGI(
	uint2 dtid, float2 uv, float viewspaceZ, float3 viewspaceNormal,
	out float o_ao, out float3 o_radiance
#ifdef SSGI_SH
	,
	out float3 o_direction
#endif
)
{
	const float2 frameScale = FrameDim * RcpTexDim;

	float2 normalizedScreenPos = uv;
	const float rcpNumSteps = rcp((float)NumSteps);
	uint2 noiseCoord = uint2(normalizedScreenPos * OUT_FRAME_DIM);
	const float2 localNoise = SpatioTemporalNoise(noiseCoord, SharedData::FrameCount);
	const float noiseStep = localNoise.y;
	const float noiseDirection = localNoise.x;

	const float3 receiverPos = ScreenToViewPosition(normalizedScreenPos, viewspaceZ);
	const float3 viewVec = normalize(-receiverPos);
	if (dot(viewspaceNormal, viewVec) < 0.0)
		viewspaceNormal = -viewspaceNormal;
	const float3 pixCenterPos = receiverPos + viewspaceNormal * SSGI_NORMAL_BIAS * viewspaceZ;

	float normHitDist = 0;
	float3 totalRadiance = 0;
	float3 fallbackRadiance = 0;
#ifdef SSGI_SH
	float3 totalDirection = 0;
	float3 fallbackDirection = 0;
#endif

#if SSGI_SLICES == 1
	{
		const uint rotation = 0;
#else
	for (uint rotation = 0; rotation < SSGI_ROTATION_COUNT; rotation++) {
#endif
		float phi = (rotation + noiseDirection) * (Math::PI / SSGI_ROTATION_COUNT);
		float3 directionVec = 0;
		sincos(phi, directionVec.y, directionVec.x);

		float2 omega_dir = float2(directionVec.x, -directionVec.y);
		float2 pixPos = dtid + 0.5;
		float2 absDir = max(abs(omega_dir), 1e-6);

		float3 planeNormal = normalize(cross(directionVec, viewVec));
		float3 tangent = cross(viewVec, planeNormal);
		float3 projectedNormalVec = viewspaceNormal - planeNormal * dot(viewspaceNormal, planeNormal);
		float projectedNormalLengthSq = dot(projectedNormalVec, projectedNormalVec);
		float projectedNormalLength = sqrt(max(projectedNormalLengthSq, 0.0));
		float3 projectedNormalNormalized = projectedNormalVec * rsqrt(max(projectedNormalLengthSq, EPSILON_LENGTH_SQ));
		float3 projectedNormalTangent = cross(projectedNormalNormalized, planeNormal);
		float cosN = clamp(dot(projectedNormalNormalized, viewVec), -1.0, 1.0);
		float sinN = clamp(dot(projectedNormalNormalized, tangent), -1.0, 1.0);
		float n = -sign(dot(projectedNormalVec, tangent)) * FastMath::ACos(cosN);

		uint globalOccludedBitfield = 0;

		[unroll] for (int sideSign = -1; sideSign <= 1; sideSign += 2)
		{
			float2 sideDir = omega_dir * sideSign;
			float2 edgeDist;
			edgeDist.x = sideDir.x >= 0 ? (OUT_FRAME_DIM.x - pixPos.x) : pixPos.x;
			edgeDist.y = sideDir.y >= 0 ? (OUT_FRAME_DIM.y - pixPos.y) : pixPos.y;
			float screenspaceRadius = min(edgeDist.x / absDir.x, edgeDist.y / absDir.y);

			[loop] for (uint step = 0; step < NumSteps; step++)
			{
				float s = (step + noiseStep) * rcpNumSteps;
				float sampleOffset = pow(abs(s), SSGI_EXP_FACTOR) * screenspaceRadius;
				sampleOffset = max(sampleOffset, 1.0 + step);

				float2 samplePxCoord = pixPos + omega_dir * sampleOffset * sideSign;
				float2 sampleUV = samplePxCoord * RCP_OUT_FRAME_DIM;

				float2 sampleScreenPos = sampleUV;
				[branch] if (any(sampleScreenPos > 1.0) || any(sampleScreenPos < 0.0)) break;

				float mipLevel = min((step + 1) / 2, 4);

				float SZ = srcWorkingDepth.SampleLevel(samplerPointClamp, sampleUV * frameScale, mipLevel);
				if (SZ <= FP_Z)
					continue;

				float3 samplePos = ScreenToViewPosition(sampleScreenPos, SZ);
				float3 sampleDelta = samplePos - pixCenterPos;
				float3 sampleHorizonVec = normalize(sampleDelta);

				float3 sampleBackHorizonVec = normalize(sampleDelta - viewVec * Thickness * viewspaceZ);

				float2 frontBackHorizon = float2(dot(sampleHorizonVec, viewVec), dot(sampleBackHorizonVec, viewVec));
				frontBackHorizon = clamp(frontBackHorizon, -1.0, 1.0);
				frontBackHorizon = float2(FastMath::ACos(frontBackHorizon.x), FastMath::ACos(frontBackHorizon.y));
				frontBackHorizon = saturate(((sideSign * -frontBackHorizon) - n + Math::HALF_PI) * Math::INV_PI);
				frontBackHorizon = sideSign > 0 ? frontBackHorizon.yx : frontBackHorizon.xy;

				uint currentOccludedBitfield = ComputeOccludedBitfield(
					frontBackHorizon.x, frontBackHorizon.y, globalOccludedBitfield);

#ifdef GI
				if (currentOccludedBitfield != 0) {
					float3 normalSample = GBuffer::DecodeNormal(
						srcNormal.SampleLevel(samplerPointClamp, sampleUV * OUT_FRAME_SCALE, mipLevel));
					if (dot(samplePos, normalSample) > 0.0)
						normalSample = -normalSample;

					float scalarWeight;
					float3 directionWeight;
					IntegrateBitfield(
						currentOccludedBitfield,
						projectedNormalNormalized, projectedNormalTangent,
						projectedNormalLength, sinN, cosN,
						normalSample, true,
						scalarWeight, directionWeight);

					const float radianceMip = clamp(log2(max(2.0 * s * screenspaceRadius * rcpNumSteps, 1.0)), 0.0, SSGI_MAX_RADIANCE_MIP);
					// Clamp each mip to its valid dynamic-resolution footprint before blending.
					const float mip0 = floor(radianceMip);
					const float mip1 = min(mip0 + 1.0, SSGI_MAX_RADIANCE_MIP);
					const float scale0 = exp2(mip0);
					const float scale1 = exp2(mip1);
					const float2 dim0 = max(floor(TexDim / scale0), 1.0);
					const float2 dim1 = max(floor(TexDim / scale1), 1.0);
					const float2 active0 = min(ceil(FrameDim / scale0), dim0);
					const float2 active1 = min(ceil(FrameDim / scale1), dim1);
					const float2 uv0 = clamp(sampleUV * FrameDim / scale0, 0.5, active0 - 0.5) / dim0;
					const float2 uv1 = clamp(sampleUV * FrameDim / scale1, 0.5, active1 - 0.5) / dim1;
					float3 sampleRadiance = max(lerp(srcRadiance.SampleLevel(samplerLinearClamp, uv0, mip0).rgb,
													srcRadiance.SampleLevel(samplerLinearClamp, uv1, mip1).rgb, frac(radianceMip)),
						0.0);
					float sampleLuminance = _NRD_LinearToYCoCg(sampleRadiance).x;
					if (scalarWeight > 0.0) {
						float3 diffuseRadiance = sampleRadiance * scalarWeight * GIStrength;
						totalRadiance += diffuseRadiance;
#	ifdef SSGI_SH
						totalDirection += directionWeight * sampleLuminance * GIStrength;
#	endif
					}
				}
#endif  // GI
			}
		}

		normHitDist += float(countbits(globalOccludedBitfield)) / float(SSGI_MAX_RAY);

#if defined(DYNAMIC_CUBEMAPS)
		if (UseDynamicCubemap != 0) {
			float3 worldPos = ViewToWorldPosition(pixCenterPos, FrameBuffer::CameraViewInverse[NRDPortEye]);
#	if defined(VR)
			worldPos += FrameBuffer::CameraPosAdjust[NRDPortEye].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#	endif
			float3 worldNormal = ViewToWorldVector(viewspaceNormal, FrameBuffer::CameraViewInverse[NRDPortEye]);
			const float skylightingDiffuse = GetDiffuseFallbackVisibility(worldPos, worldNormal);
			float3 iblRatio = 1.0;
#	if defined(IBL)
			[branch] if (SharedData::iblSettings.EnableIBL && SharedData::iblSettings.DALCMode < 2)
				iblRatio = ImageBasedLighting::GetIBLRatio();
#	endif
			float openWeight;
			float3 openDirectionWeight;
			IntegrateBitfield(
				~globalOccludedBitfield,
				projectedNormalNormalized, projectedNormalTangent,
				projectedNormalLength, sinN, cosN,
				float3(0, 0, 0), false,
				openWeight, openDirectionWeight);

			if (openWeight > 0.0) {
				const float3 rayDir = dot(openDirectionWeight, openDirectionWeight) > EPSILON_LENGTH_SQ ? normalize(openDirectionWeight) : viewspaceNormal;
				float3 worldDir = ViewToWorldVector(rayDir, FrameBuffer::CameraViewInverse[NRDPortEye]);
				float3 fallbackSample = SampleDiffuseFallbackCubemap(worldPos, worldDir, iblRatio, skylightingDiffuse);
				fallbackRadiance += fallbackSample * openWeight;
#	ifdef SSGI_SH
				fallbackDirection += openDirectionWeight * _NRD_LinearToYCoCg(fallbackSample).x;
#	endif
			}
		}
#endif
	}

	normHitDist /= SSGI_ROTATION_COUNT;
	totalRadiance /= SSGI_ROTATION_COUNT;
	fallbackRadiance /= SSGI_ROTATION_COUNT;
#ifdef SSGI_SH
	totalDirection /= SSGI_ROTATION_COUNT;
	fallbackDirection /= SSGI_ROTATION_COUNT;
#endif

	normHitDist = saturate(normHitDist);
	// REBLUR defines normalized hit distance as diffuse AO/visibility: nearby occlusion tends to 0,
	// while open or distant geometry tends to 1. Exact 0 is reserved for an invalid/skipped lobe.
	normHitDist = max(saturate(1 - normHitDist), NRD_EPS);
#ifdef SSGI_SH
	float fallbackLuminance = _NRD_LinearToYCoCg(fallbackRadiance).x;
#endif
	fallbackRadiance = pow(abs(fallbackRadiance), SSGI_FALLBACK_POWER) * DiffuseCubemapMult;
	// The open-bit integration supplies directional visibility, while the final
	// GTAO visibility also represents unresolved local occlusion. Apply both to
	// ambient cubemap fallback; screen-space hit radiance remains unchanged.
	// AOPower shapes only this fallback occlusion: traced GI already carries its own visibility.
	fallbackRadiance *= pow(normHitDist, AOPower * (IsSkinPixel(dtid) ? SSGI_SKIN_FALLBACK_AO_SCALE : 1.0));

	o_ao = normHitDist;
	o_radiance = totalRadiance + fallbackRadiance;
#ifdef SSGI_SH
	// NRD SH stores the first directional moment. Keep its magnitude (directionality) and use
	// world space so temporal history and the world-space resolve guides share one basis.
	float fallbackLuminanceScale = _NRD_LinearToYCoCg(fallbackRadiance).x / max(fallbackLuminance, EPSILON_DIVISION);
	float3 directionalMoment = totalDirection + fallbackDirection * fallbackLuminanceScale;
	float radianceLuminance = _NRD_LinearToYCoCg(o_radiance).x;
	float3 averageDirectionVS = directionalMoment / max(radianceLuminance, EPSILON_DIVISION);
	// Preserve the first-moment magnitude; normalizing here would falsely turn
	// diffuse or opposing illumination into a fully directional lobe.
	o_direction = ViewToWorldVector(averageDirectionVS, FrameBuffer::CameraViewInverse[NRDPortEye]);
#endif
}

[numthreads(8, 8, 1)] void main(const uint2 dtid : SV_DispatchThreadID) {
	const float2 frameScale = FrameDim * RcpTexDim;

#if defined(SSGI_QUARTER)
	// Trace one pixel per 2x2 block. Cycle through all four phases so REBLUR's
	// hit-distance reconstruction and temporal accumulation receive fresh data.
	uint2 phaseOffset = uint2(FrameIndex & 1u, (FrameIndex >> 1u) & 1u);
	uint2 pxCoord = dtid * 2u + phaseOffset;
	if (any(pxCoord >= uint2(FrameDim)))
		return;
	uint2 outCoord = pxCoord;
#elif defined(SSGI_HALF)
	uint colOffset = (dtid.y + FrameIndex) & 1;
	uint2 pxCoord = uint2(dtid.x * 2 + colOffset, dtid.y);
	uint2 outCoord = dtid.xy;
#else
	uint2 pxCoord = dtid;
	uint2 outCoord = dtid;
#endif

	if (any(pxCoord >= uint2(FrameDim)))
		return;
	float2 uv = (pxCoord + .5) * RCP_OUT_FRAME_DIM;

	float viewspaceZ = READ_DEPTH(srcWorkingDepth, pxCoord);
	if (viewspaceZ <= FP_Z) {
#ifdef SSGI_SH
		float4 sh1;
		outRadianceHitDist[outCoord] = REBLUR_FrontEnd_PackSh(float3(0, 0, 0), 0, float3(0, 0, 0), sh1, true);
		outSH1[outCoord] = sh1;
#else
		outRadianceHitDist[outCoord] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(float3(0, 0, 0), 0, true);
#endif
		return;
	}

	float2 normalSample = FULLRES_LOAD(srcNormal, pxCoord, uv * OUT_FRAME_SCALE, samplerLinearClamp);
	float3 viewspaceNormal = GBuffer::DecodeNormal(normalSample);

	float normHitDist = 0;
	float3 radiance = 0;
#ifdef SSGI_SH
	float3 direction = 0;
#endif

	CalculateGI(pxCoord, uv, viewspaceZ, viewspaceNormal, normHitDist, radiance
#ifdef SSGI_SH
		,
		direction
#endif
	);

	radiance = ClampDenoiserRadiance(filterNaN(radiance));

#ifdef SSGI_QUARTER
	// One out of four pixels carries a sample. Compensate its energy so the
	// spatially and temporally filtered signal remains unbiased.
	radiance *= 4.0;
#endif

#ifdef SSGI_SH
	float4 sh1;
	outRadianceHitDist[outCoord] = REBLUR_FrontEnd_PackSh(radiance, normHitDist, direction, sh1, true);
	outSH1[outCoord] = sh1;
#else
	outRadianceHitDist[outCoord] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(radiance, normHitDist, true);
#endif
}
