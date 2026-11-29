#include "Common/ReverseZ.hlsli"
#include "NRD/Eye.hlsli"
// Hi-Z hierarchical specular ray march for screen-space reflections.
// Ported from sssrupdate branch (ssrt_raymarch.hlsl / ssrt_common.hlsli).
//
// Copyright (C) 2024 Advanced Micro Devices, Inc.  (Hi-Z ray march)
// SPDX-License-Identifier: MIT

#include "Common/BRDF.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "NRD/NRDReblurSH.hlsli"
#include "NRD/OpenShadersRadiance.hlsli"
#include "ScreenSpaceReflections/common.hlsli"
#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);
Texture2D<float4> ScreenColorTexture : register(t2);
Texture2D<float> DepthTextureMips : register(t3);
Texture2D<float4> ColorPyramidTexture : register(t7);
#if defined(DYNAMIC_CUBEMAPS)
TextureCube<float3> EnvTexture : register(t4);
TextureCube<float3> EnvReflectionsTexture : register(t5);
#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_PROBE_REGISTER t6
#		define SKYLIGHTING_COVERAGE_REGISTER t18
#		define SKYLIGHTING_ZENITH_REGISTER t19
#		include "Skylighting/Skylighting.hlsli"
#	endif
#endif

RWTexture2D<float4> OutSpecRadianceHitDist : register(u0);

SamplerState LinearSampler : register(s1);

static const float DenoiserMaxExposedLuminance = 16.0;
static const float ColorPyramidMaxMip = 4.0;

float3 SampleColorPyramid(float2 hitPixel, float mip)
{
	uint width, height, levels;
	ColorPyramidTexture.GetDimensions((uint)mip, width, height, levels);
	const float scale = exp2(mip + 1.0);
	const float2 dims = float2(width, height);
	const float2 active = min(ceil(FrameDim / scale), dims);
	const float2 sampleUV = clamp(hitPixel / scale, 0.5, active - 0.5) / dims;
	return ColorPyramidTexture.SampleLevel(LinearSampler, sampleUV, mip).rgb;
}

float3 ClampDenoiserRadiance(float3 radiance)
{
	const float maxLuminance = DenoiserMaxExposedLuminance;
	const float luminance = Color::RGBToLuminance(radiance);
	return luminance > maxLuminance ? radiance * (maxLuminance / luminance) : radiance;
}

///////////////////////////////////////////////////////////////////////////////
// Importance sampling helpers (from ssrt_common.hlsli)
///////////////////////////////////////////////////////////////////////////////

#define Pow2(x) ((x) * (x))

float3 ImportanceSampleGGX(float2 E, float a2)
{
	float Phi = 2 * Math::PI * E.x;
	float CosTheta = sqrt((1 - E.y) / (1 + (a2 - 1) * E.y));
	float SinTheta = sqrt(1 - CosTheta * CosTheta);

	float3 H;
	H.x = SinTheta * cos(Phi);
	H.y = SinTheta * sin(Phi);
	H.z = CosTheta;

	return H;
}

float3 SampleGGXVNDF(float3 Ve, float alpha_x, float alpha_y, float U1, float U2)
{
	float3 Vh = normalize(float3(alpha_x * Ve.x, alpha_y * Ve.y, Ve.z));
	float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
	float3 T1 = lensq > 0 ? float3(-Vh.y, Vh.x, 0) * rsqrt(lensq) : float3(1, 0, 0);
	float3 T2 = cross(Vh, T1);
	float r = sqrt(U1);
	float phi = 2.0 * Math::PI * U2;
	float t1 = r * cos(phi);
	float t2 = r * sin(phi);
	float s = 0.5 * (1.0 + Vh.z);
	t2 = (1.0 - s) * sqrt(1.0 - t1 * t1) + s * t2;
	float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0, 1.0 - t1 * t1 - t2 * t2)) * Vh;
	float3 Ne = normalize(float3(alpha_x * Nh.x, alpha_y * Nh.y, max(0.0, Nh.z)));
	return Ne;
}

float2 Hammersley16(uint Index, uint NumSamples, uint2 Random)
{
	float E1 = frac((float)Index / NumSamples + float(Random.x) * (1.0 / 65536.0));
	float E2 = float((reversebits(Index) >> 16) ^ Random.y) * (1.0 / 65536.0);
	return float2(E1, E2);
}

float GetSpecularOcclusionFromAmbientOcclusion(float NdotV, float ao, float roughness)
{
	return saturate(pow(abs(NdotV + ao), exp2(-16.0 * roughness - 1.0)) - 1.0 + ao);
}

void GetNormalRoughness(uint2 dtid, out float3 normal, out float roughness)
{
	float3 normalGlossiness = NormalRoughnessTexture[dtid];
	normal = GBuffer::DecodeNormal(normalGlossiness.xy);
	roughness = 1.0f - normalGlossiness.z;
}

float3x3 CreateSpecTBN(float3 N)
{
	float3 U;
	if (abs(N.z) > 0.0) {
		float k = sqrt(N.y * N.y + N.z * N.z);
		U.x = 0.0;
		U.y = -N.z / k;
		U.z = N.y / k;
	} else {
		float k = sqrt(N.x * N.x + N.y * N.y);
		U.x = N.y / k;
		U.y = -N.x / k;
		U.z = 0.0;
	}

	float3x3 TBN;
	TBN[0] = U;
	TBN[1] = cross(N, U);
	TBN[2] = N;
	return transpose(TBN);
}

///////////////////////////////////////////////////////////////////////////////
// Noise generation
///////////////////////////////////////////////////////////////////////////////

float2 SampleRandomVector2DBaked(uint2 pixel)
{
	int3 seed = int3(pixel.xy, 0);
	seed.z = Random::pcg3d(int3(seed.xy, SharedData::FrameCount)).x;
	uint2 xi = Random::pcg3d(seed).xy / 0x10000;
	float2 E = Hammersley16(0, 1, xi);
	E.y = lerp(E.y, 0, BRDFBias);
	return E;
}

///////////////////////////////////////////////////////////////////////////////
// Reflection sampling
///////////////////////////////////////////////////////////////////////////////

float3 Sample_GGX_VNDF_Hemisphere(float3 Ve, float alpha, float U1, float U2) { return SampleGGXVNDF(Ve, alpha, alpha, U1, U2); }

float3 SampleReflectionVector(float3 view_direction, float3 normal, float roughness, int2 dispatch_thread_id)
{
	if (roughness < 0.001f) {
		return reflect(view_direction, normal);
	}
	float3x3 tbn_transform = CreateSpecTBN(normal);
	float3 view_direction_tbn = mul(-view_direction, tbn_transform);
	float2 u = SampleRandomVector2DBaked(dispatch_thread_id);
	float3 sampled_normal_tbn = ImportanceSampleGGX(u, roughness * roughness * roughness * roughness);
	float3 reflected_direction_tbn = reflect(-view_direction_tbn, sampled_normal_tbn);
	float3x3 inv_tbn_transform = transpose(tbn_transform);
	return mul(reflected_direction_tbn, inv_tbn_transform);
}

///////////////////////////////////////////////////////////////////////////////
// Hi-Z ray march
///////////////////////////////////////////////////////////////////////////////

#define SSRT_FLOAT_MAX 3.402823466e+38
#define HIZ_MAX_ITERATIONS SpecMaxSteps
#define HIZ_MIN_MIP 0
#define SSRT_DEPTH_HIERARCHY_MAX_MIP (SpecMaxMips - 1)

float3 ProjectPosition(float3 origin, float4x4 mat)
{
	float4 projected = mul(mat, float4(origin, 1));
	projected.xyz /= projected.w;
	projected.xy = 0.5 * projected.xy + 0.5;
	projected.y = (1 - projected.y);
	projected.z = FrameBuffer::ToStandardDepth(projected.z);
	return projected.xyz;
}

float3 ProjectDirection(float3 origin, float3 direction, float3 screen_space_origin, float4x4 mat)
{
	float3 offsetted = ProjectPosition(origin + direction, mat);
	return offsetted - screen_space_origin;
}

float3 InvProjectPosition(float3 coord, float4x4 mat)
{
	coord.y = (1 - coord.y);
	coord.xy = 2 * coord.xy - 1;
	coord.z = FrameBuffer::ToStandardDepth(coord.z);
	float4 projected = mul(mat, float4(coord, 1));
	projected.xyz /= projected.w;
	return projected.xyz;
}

float2 SSRT_GetMipResolution(float2 screen_dimensions, int mip_level)
{
	return screen_dimensions * exp2(-float(mip_level));
}

uint2 SSRT_GetMipExtent(int mip)
{
	uint width, height, levels;
	DepthTextureMips.GetDimensions(mip, width, height, levels);
	const uint scale = 1u << mip;
	return min(uint2(width, height), max(uint2(1, 1), (uint2(FrameDim) + scale - 1u) / scale));
}

float SSRT_LoadDepth(int2 pixel_coordinate, int mip)
{
	return DepthTextureMips.Load(int3(clamp(pixel_coordinate, int2(0, 0), int2(SSRT_GetMipExtent(mip)) - 1), mip)).x;
}

float2 SSRT_CellBoundary(float2 mipPosition, float2 mipResolutionInv, float2 floorOffset, uint2 mipExtent)
{
	float2 extent = float2(mipExtent);
	float2 cell = clamp(floor(mipPosition), 0.0, extent - 1.0);
	float2 boundary = (cell + floorOffset) * mipResolutionInv;
	return float2(cell.x == extent.x - 1.0 && floorOffset.x > 0.0 ? 1.0 : min(boundary.x, 1.0),
		cell.y == extent.y - 1.0 && floorOffset.y > 0.0 ? 1.0 : min(boundary.y, 1.0));
}

float3 SSRT_ScreenSpaceToViewSpace(float3 screen_space_position)
{
	return InvProjectPosition(screen_space_position, FrameBuffer::CameraProjInverse[NRDPortEye]);
}

void SSRT_InitialAdvanceRay(float3 origin,
	float3 direction,
	float3 inv_direction,
	float2 current_mip_resolution,
	float2 current_mip_resolution_inv,
	float2 floor_offset,
	float2 uv_offset,
	uint2 mipExtent,
	out float3 position,
	out float current_t)
{
	float2 current_mip_position = current_mip_resolution * origin.xy;
	float2 xy_plane = SSRT_CellBoundary(current_mip_position, current_mip_resolution_inv, floor_offset, mipExtent) + uv_offset;
	float2 t = xy_plane * inv_direction.xy - origin.xy * inv_direction.xy;
	current_t = min(t.x, t.y);
	position = origin + current_t * direction;
}

bool SSRT_AdvanceRay(float3 origin,
	float3 direction,
	float3 inv_direction,
	float2 current_mip_position,
	float2 current_mip_resolution_inv,
	float2 floor_offset,
	float2 uv_offset,
	uint2 mipExtent,
	float surface_z,
	inout float3 position,
	inout float current_t)
{
	float2 xy_plane = SSRT_CellBoundary(current_mip_position, current_mip_resolution_inv, floor_offset, mipExtent) + uv_offset;
	float3 boundary_planes = float3(xy_plane, surface_z);

	float3 t = boundary_planes * inv_direction - origin * inv_direction;
	t.z = direction.z > 0 ? t.z : SSRT_FLOAT_MAX;

	float t_min = min(min(t.x, t.y), t.z);
	bool above_surface = surface_z > position.z;
	bool skipped_tile = asuint(t_min) != asuint(t.z) && above_surface;
	current_t = above_surface ? t_min : current_t;
	position = origin + current_t * direction;

	return skipped_tile;
}

float3 SSRT_HierarchicalRaymarch(float3 origin,
	float3 direction,
	float2 screen_size,
	int most_detailed_mip,
	uint max_traversal_intersections,
	out bool valid_hit)
{
	const float3 inv_direction = abs(direction) > float(1.0e-12) ? float(1.0) / direction : SSRT_FLOAT_MAX;

	int current_mip = most_detailed_mip;
	float2 current_mip_resolution = SSRT_GetMipResolution(screen_size, current_mip) * (FrameDim * RcpTexDim);
	float2 current_mip_resolution_inv = rcp(current_mip_resolution);
	uint2 current_mip_extent = SSRT_GetMipExtent(current_mip);

	float2 uv_offset = 0.005 * exp2(most_detailed_mip) / (screen_size * (FrameDim * RcpTexDim));
	uv_offset = direction.xy < 0 ? -uv_offset : uv_offset;

	float2 floor_offset = direction.xy < 0 ? 0 : 1;

	float current_t;
	float3 position;
	SSRT_InitialAdvanceRay(origin, direction, inv_direction, current_mip_resolution, current_mip_resolution_inv, floor_offset, uv_offset, current_mip_extent, position, current_t);

	uint num_iters = 0;
	while (num_iters < max_traversal_intersections && current_mip >= most_detailed_mip) {
		if (any(position.xy >= float2(1.0, 1.0)) || any(position.xy < float2(0.0, 0.0)))
			break;
		if (position.z > float(1.0) - float(1.0e-6))
			break;

		float2 current_mip_position = current_mip_resolution * position.xy;
		float surface_z = DepthTextureMips.Load(int3(clamp(int2(current_mip_position), int2(0, 0), int2(current_mip_extent) - 1), current_mip)).x;
		bool skipped_tile = SSRT_AdvanceRay(origin, direction, inv_direction, current_mip_position, current_mip_resolution_inv, floor_offset, uv_offset, current_mip_extent, surface_z, position, current_t);
		bool nextMipIsOutOfRange = skipped_tile && (current_mip >= int(SSRT_DEPTH_HIERARCHY_MAX_MIP));
		if (!nextMipIsOutOfRange) {
			current_mip += skipped_tile ? 1 : -1;
			current_mip_resolution *= skipped_tile ? 0.5 : 2;
			current_mip_resolution_inv *= skipped_tile ? 2 : 0.5;
			if (current_mip >= most_detailed_mip)
				current_mip_extent = SSRT_GetMipExtent(current_mip);
		}
		++num_iters;
	}

	bool left_screen = any(position.xy >= 1.0) || any(position.xy < 0.0) || position.z >= 1.0 - 1e-6 || position.z < 0.0;
	valid_hit = current_mip < most_detailed_mip && !left_screen;
	return position;
}

///////////////////////////////////////////////////////////////////////////////
// Hit validation
///////////////////////////////////////////////////////////////////////////////

float SSRT_ValidateHit(float3 hit,
	float2 uv,
	float3 view_space_ray_origin,
	float2 screen_size,
	float depth_buffer_thickness,
	out float ray_length,
	out float occlusion,
	out bool isBackfaceHit)
{
	ray_length = 0.0f;
	occlusion = 1.f;
	isBackfaceHit = false;

	if ((hit.x < 0.0f) || (hit.y < 0.0f) || (hit.x >= 1.0f) || (hit.y >= 1.0f)) {
		return 0.0f;
	}

	int2 texel_coords = int2(screen_size * hit.xy * (FrameDim * RcpTexDim));
	float surface_z = SSRT_LoadDepth(texel_coords, 0);
	if (surface_z == 1.0) {
		return 0;
	}

	float3 view_space_surface = SSRT_ScreenSpaceToViewSpace(float3(hit.xy, surface_z));
	float3 view_space_hit = SSRT_ScreenSpaceToViewSpace(hit);
	float distance = length(view_space_surface - view_space_hit);
	float3 view_space_ray_direction = view_space_hit - view_space_ray_origin;
	ray_length = length(view_space_ray_direction);

	float confidence = 1.0f - smoothstep(0.0f, depth_buffer_thickness, distance);
	confidence *= confidence;

	float3 hit_normalVS = GBuffer::DecodeNormal(NormalRoughnessTexture[texel_coords].xy);
	if (dot(hit_normalVS, view_space_ray_direction) > 0) {
		occlusion = 1 - confidence;
		isBackfaceHit = true;
		return 0;
	}

	float2 render_size = screen_size * (FrameDim * RcpTexDim);
	float2 manhattan_dist = abs(hit.xy - uv);
	if ((manhattan_dist.x < (2.f / render_size.x)) && (manhattan_dist.y < (2.f / render_size.y))) {
		occlusion = 1 - confidence;
		return 0;
	}

	return confidence;
}

///////////////////////////////////////////////////////////////////////////////
// Main
///////////////////////////////////////////////////////////////////////////////

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	uint2 screen_size = uint2(TexDim);
	const float2 depth_screen_size = float2(screen_size);

	uint2 fullResCoords;
	uint2 outPixelPos;

#if defined(SSR_HALF)
	uint colOffset = ((DTid.y + FrameIndex) & 1) ^ 1;
	fullResCoords = uint2(DTid.x * 2 + colOffset, DTid.y);
	outPixelPos = DTid.xy;
#else
	fullResCoords = DTid.xy;
	outPixelPos = DTid.xy;
#endif

	const uint2 activeScreenSize = uint2(FrameDim);
	if (any(fullResCoords >= activeScreenSize))
		return;

	float depth = FrameBuffer::ToStandardDepth(DepthTexture[fullResCoords].x);
	if (depth >= 1.0 - 1e-6) {
		OutSpecRadianceHitDist[outPixelPos] = 0;
		return;
	}

	float2 uv = float2(fullResCoords + 0.5) * RcpFrameDim;

	float3 normalVS;
	float roughness;
	GetNormalRoughness(fullResCoords, normalVS, roughness);
	roughness = clamp(roughness, 0.02f, 1.0f);

	int most_detailed_mip = HIZ_MIN_MIP;

	float z;
	if (most_detailed_mip == 0) {
		z = depth;
	} else {
		float2 mip_resolution = SSRT_GetMipResolution(depth_screen_size, most_detailed_mip);
		z = SSRT_LoadDepth(uv * mip_resolution * (FrameDim * RcpTexDim), most_detailed_mip);
	}

	float3 screen_uv_space_ray_origin = float3(uv, z);
	float3 view_space_ray = InvProjectPosition(screen_uv_space_ray_origin, FrameBuffer::CameraProjInverse[NRDPortEye]);
	float3 view_space_surface_normal = normalVS;
	float3 view_space_ray_direction = normalize(view_space_ray);
	float viewZ = abs(view_space_ray.z);
	static const float3 kHitDistParams = float3(HitDistA, HitDistB, HitDistC);

#if defined(DYNAMIC_CUBEMAPS) && defined(SKYLIGHTING)
	float3 unbiased_view_space_ray = view_space_ray;
#endif

	view_space_ray += view_space_surface_normal * NormalBias * view_space_ray.z * GAME_UNIT_TO_M;

	float3 view_space_reflected_direction = SampleReflectionVector(view_space_ray_direction, view_space_surface_normal, roughness, fullResCoords);
	screen_uv_space_ray_origin = ProjectPosition(view_space_ray, FrameBuffer::CameraProj[NRDPortEye]);
	float3 screen_space_ray_direction = ProjectDirection(view_space_ray, view_space_reflected_direction, screen_uv_space_ray_origin, FrameBuffer::CameraProj[NRDPortEye]);

	const float traceWeight = saturate((MaxTraceRoughness - roughness) * 10.0);
	bool valid_hit = false;
	float thickness = SpecThickness + roughness * 10.0;
	float3 hit = 0;
	[branch] if (traceWeight > 0.0)
	{
		hit = SSRT_HierarchicalRaymarch(screen_uv_space_ray_origin,
			screen_space_ray_direction,
			depth_screen_size,
			most_detailed_mip,
			HIZ_MAX_ITERATIONS,
			valid_hit);
	}

	float ray_length = 0.0f;
	float occlusion = 1.0f;
	bool isBackfaceHit = false;
	float confidence = 0.0f;
	if (valid_hit && all(isfinite(hit))) {
		confidence = SSRT_ValidateHit(hit, uv, view_space_ray, screen_size, thickness, ray_length, occlusion, isBackfaceHit);
	}
	confidence *= traceWeight;
	float screenConfidence = isBackfaceHit ? traceWeight : confidence;
	float3 sampleColor = 0;
	if (confidence > 0.0f) {
		const float2 hitPixel = clamp(hit.xy * FrameDim, 0.5, FrameDim - 0.5);
		const float2 sampleUV = hitPixel * RcpTexDim;
		sampleColor = NRDPort::SceneToLinear(ScreenColorTexture.SampleLevel(LinearSampler, sampleUV, 0).xyz);
		const float footprint = 1.0 + (4.0 / 3.0) * length((hit.xy - uv) * FrameDim) * roughness * roughness;
		const float lod = log2(footprint);
		[branch] if (lod > 0.0)
		{
			const float pyramidMip = clamp(lod - 1.0, 0.0, ColorPyramidMaxMip);
			const float lowMip = floor(pyramidMip);
			const float highMip = min(lowMip + 1.0, ColorPyramidMaxMip);
			const float3 prefiltered = lerp(SampleColorPyramid(hitPixel, lowMip), SampleColorPyramid(hitPixel, highMip), frac(pyramidMip));
			sampleColor = lerp(sampleColor, prefiltered, saturate(lod));
		}
		sampleColor *= SharedData::ssrSettings.SpecularMult;
	}

#if defined(DYNAMIC_CUBEMAPS)
	if (SpecUseDynamicCubemap != 0 && (confidence < 1.0f)) {
		float3 world_space_reflected_direction = mul(FrameBuffer::CameraViewInverse[NRDPortEye], float4(reflect(view_space_ray_direction, view_space_surface_normal), 0)).xyz;
		const float envLevel = roughness * 8.0;
		float3 biased_view_space_ray_direction = normalize(view_space_ray);
		const float NdotV = saturate(dot(-biased_view_space_ray_direction, view_space_surface_normal));
		float3 envSampleRaw = EnvTexture.SampleLevel(LinearSampler, world_space_reflected_direction, envLevel);
		float3 envColor = envSampleRaw;

#	if defined(SKYLIGHTING)
		float skylightingSpecular = 1.0;
		float skylightingVisibility = 1.0;
		if (!SharedData::InInterior) {
			float3 world_space_normal = normalize(mul(FrameBuffer::CameraViewInverse[NRDPortEye], float4(normalVS, 0)).xyz);
			float3 positionMS = mul(FrameBuffer::CameraViewInverse[NRDPortEye], float4(unbiased_view_space_ray, 1)).xyz;
#		if defined(VR)
			positionMS += FrameBuffer::CameraPosAdjust[NRDPortEye].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#		endif
			float3 world_space_view = normalize(mul(FrameBuffer::CameraViewInverse[NRDPortEye], float4(-view_space_ray_direction, 0)).xyz);

			sh2 skylightingSH = Skylighting::Sample(positionMS, world_space_normal);
			skylightingSH = Skylighting::SampleSpecular(skylightingSH, positionMS);
			float fadeOutFactor = Skylighting::GetHorizontalFadeOutFactor(positionMS);
			skylightingVisibility = Skylighting::EvaluateVisibility(skylightingSH, fadeOutFactor);
			skylightingSpecular = Skylighting::EvaluateSpecular(skylightingSH, SphericalHarmonics::FauxSpecularLobe(world_space_normal, world_space_view, roughness), fadeOutFactor);
		}
#	endif

#	if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			float directionalAmbientColorSpecular = Color::RGBToLuminance(Color::Ambient(max(0, SharedData::GetAmbient(world_space_reflected_direction)))) * Color::ReflectionNormalisationScale;
			float3 envSpecular, skySpecular;
			float specularVisibility = 1.0, skyVisibility = 1.0;
#		if defined(SKYLIGHTING)
			specularVisibility = skylightingSpecular;
			skyVisibility = skylightingVisibility;
#		endif
			ImageBasedLighting::ComputeSpecularIBL(EnvTexture, EnvReflectionsTexture, LinearSampler,
				world_space_reflected_direction, envLevel, directionalAmbientColorSpecular,
				specularVisibility, skyVisibility, envSpecular, skySpecular);
			envColor = envSpecular + skySpecular;
		} else
#	endif
		{
			float directionalAmbientColorSpecular = Color::RGBToLuminance(Color::Ambient(max(0, SharedData::GetAmbient(world_space_reflected_direction)))) * Color::ReflectionNormalisationScale;
#	if defined(SKYLIGHTING)
			if (SharedData::InInterior) {
				float envLum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15));
				envColor = Color::IrradianceToLinear((envSampleRaw / max(envLum, 0.001)) * directionalAmbientColorSpecular);
			} else {
				float3 fullIrradiance = 0;
				if (skylightingSpecular > 0.0) {
					float3 fullSample = EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, envLevel);
					float fullLum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15));
					fullIrradiance = Color::IrradianceToLinear((fullSample / max(fullLum, 0.001)) * directionalAmbientColorSpecular);
				}

				float3 envIrradiance = 0;
				if (skylightingSpecular < 1.0) {
					float envLum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15));
					float dalcScaled = Color::IrradianceToGamma(Color::IrradianceToLinear(directionalAmbientColorSpecular) * skylightingSpecular);
					envIrradiance = Color::IrradianceToLinear((envSampleRaw / max(envLum, 0.001)) * dalcScaled);
				}

				envColor = lerp(envIrradiance, fullIrradiance, skylightingSpecular);
			}
#	else
			float3 fullSample = EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, envLevel);
			float fullLum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15));
			envColor = Color::IrradianceToLinear((fullSample / max(fullLum, 0.001)) * directionalAmbientColorSpecular);
#	endif
		}

		envColor *= SpecCubemapMult;
		float ao = lerp(1.0, occlusion, OcclusionStrength);
		ao = GetSpecularOcclusionFromAmbientOcclusion(NdotV, ao, roughness);
		envColor *= ao;
		sampleColor.xyz = lerp(envColor, sampleColor.xyz, confidence);
	}
#endif

	// Cubemap blending already applies confidence; otherwise fade the screen contribution against zero.
#if defined(DYNAMIC_CUBEMAPS)
	if (SpecUseDynamicCubemap == 0)
#endif
		sampleColor *= confidence;

	float normHitDist;
	if (screenConfidence > 0.01f) {
		normHitDist = REBLUR_FrontEnd_GetNormHitDist(ray_length, viewZ, kHitDistParams, roughness);
	} else {
		normHitDist = 0.0;
#if defined(DYNAMIC_CUBEMAPS)
		if (SpecUseDynamicCubemap != 0)
			normHitDist = 1.0;
#endif
	}
	OutSpecRadianceHitDist[outPixelPos] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(ClampDenoiserRadiance(sampleColor), normHitDist, true);
}
