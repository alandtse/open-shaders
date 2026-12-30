#ifndef ILLUMINATION_SURFACE_HLSLI
#define ILLUMINATION_SURFACE_HLSLI
#include "Common/IlluminationMaterialFlags.hlsli"
#include "IlluminationCutout.hlsli"

uint PackedTexel(uint tile, uint2 coord)
{
	const uint2 p = coord & (kHitTextureSide - 1);
	return Atlas.Load(4 * ((tile * kHitTextureSide + p.y) * kHitTextureSide + p.x));
}

float3 Texel(uint tile, uint2 coord)
{
	const uint rgba = PackedTexel(tile, coord);
	const float3 color = float3(rgba & 255, (rgba >> 8) & 255, (rgba >> 16) & 255) / 255.0f;
	return select(color <= 0.04045f, color / 12.92f, pow((color + 0.055f) / 1.055f, 2.4f));
}

float3 SampleTile(uint tile, float2 uv)
{
	const float2 xy = frac(uv) * kHitTextureSide - 0.5f;
	const float2 w = frac(xy);
	const uint2 p = uint2(int2(floor(xy)));
	return lerp(lerp(Texel(tile, p), Texel(tile, p + uint2(1, 0)), w.x),
		lerp(Texel(tile, p + uint2(0, 1)), Texel(tile, p + 1), w.x), w.y);
}

#if defined(RTI_SURFACE_MATERIALS)
#include "NativeIce.hlsli"

ByteAddressBuffer PrimaryHits : register(t11);
cbuffer PrimaryPolicy : register(b1)
{
	uint HasPrimaryHits;
	uint HasNativeMaterials;
};

uint3 PrimaryHit(uint2 pixel)
{
	return PrimaryHits.Load3((pixel.x + pixel.y * Size.x) * kPrimaryRecordBytes);
}

// Separate approximate ambient samples from screen samples with full lighting.
static const uint kApproximateSurface = 0x9e3779b9u;

uint SurfaceCacheKey(float3 world, uint instance)
{
	const uint key = RaytracedIllumination::CacheKey(world);
	if (!HasNativeMaterials || !HasPrimaryHits || instance >= StaticCount)
		return key;
	const HitInstance entry = StaticDirectory.Load<HitInstance>(instance * sizeof(HitInstance));
	return key ^ entry.materialKey ^ entry.reference;
}

struct SurfaceResponse
{
	float3 albedo;
	float3 emission;
};

float3 MaterialTexel(uint index, bool moving, bool mapped, float2 uv, float footprint)
{
	const HitTexture material = Textures[index + (moving ? StaticTextures : 0)];
	if (!mapped || material.tile == kHitNoResource || footprint >= 1)
		return material.average;
	return lerp(SampleTile(material.tile, uv), material.average, saturate(footprint));
}

// RMAOS is linear data. The alpha byte is the dielectric multiplier, never opacity.
float4 ResponseTexel(uint tile, uint2 coord)
{
	const uint rgba = PackedTexel(tile, coord);
	return float4(rgba & 255, (rgba >> 8) & 255, (rgba >> 16) & 255, rgba >> 24) / 255.0f;
}

bool ReadResponse(HitPart part, bool moving, bool mapped, float2 uv, float footprint, out float4 response)
{
	response = 0;
	if (part.responseTexture == kHitNoResource)
		return false;
	const HitTexture material = Textures[part.responseTexture + (moving ? StaticTextures : 0)];
	if (material.average.r < 0)
		return false;
	response = float4(material.average, 1);
	[branch] if (mapped && material.tile != kHitNoResource && footprint < 1) {
		const float2 xy = frac(uv) * kHitTextureSide - 0.5f;
		const float2 w = frac(xy);
		const uint2 p = uint2(int2(floor(xy)));
		const float4 sampleValue = lerp(lerp(ResponseTexel(material.tile, p), ResponseTexel(material.tile, p + uint2(1, 0)), w.x),
			lerp(ResponseTexel(material.tile, p + uint2(0, 1)), ResponseTexel(material.tile, p + 1), w.x), w.y);
		response = lerp(sampleValue, response, saturate(footprint));
	}
	response.xw = saturate(response.xw * UnpackUV(part.responseScales));
	return true;
}

float DiffuseShare(float4 response)
{
	return (1 - response.g) * response.b;
}

SurfaceResponse EvaluateSurface(HitPart part, bool moving, bool mapped, float2 uv, float footprint, bool diffuse)
{
	SurfaceResponse result;
	static const float kNeutral = 0.18f;
	result.albedo = part.tint * (part.textureIndex == kHitNoResource ? kNeutral :
		MaterialTexel(part.textureIndex, moving, mapped, uv, footprint));
	result.emission = part.emission;
	if (any(result.emission > 0)) {
		if (part.glowTexture != kHitNoResource)
			result.emission *= MaterialTexel(part.glowTexture, moving, mapped, uv, footprint);
		if (!(part.flags & kIlluminationSelfLit))
			result.emission *= saturate(result.albedo);
		if (diffuse && (Flags & kHitGlowLamps) && (part.flags & kIlluminationGlowing))
			result.emission = 0;
	}
	float4 response;
	if (ReadResponse(part, moving, mapped, uv, footprint, response)) {
		// A diffuse bounce cannot carry a metal's mirror lobe. Reflection hits
		// approximate the missing next bounce with tinted ambient light.
		result.albedo *= diffuse ? DiffuseShare(response) : response.b;
	}
	return result;
}

void ApplyCoating(uint flags, float3 world, float distance, inout float3 normal, inout float3 albedo)
{
	if (flags & kIlluminationIce) {
		float noise;
		const float3 ice = NativeIceReflectance(normal, world, distance, 1, noise);
		albedo = lerp(albedo, ice, kIceTintStrength);
	}
	if (flags & (kIlluminationSnow | kIlluminationProjectedSnow)) {
		const float coverage = (flags & kIlluminationSnow) ? 1.0f : saturate(normal.z);
		NativeSnowSurface snow;
		const float footprint = distance / max(Size.y, 1u);
		if (coverage > 0 && NativeEvaluateSnowSurface(coverage, world, normal, footprint, false, snow)) {
			albedo = lerp(albedo, snow.diffuseReflectance, coverage);
			normal = normalize(lerp(normal, snow.normal, coverage));
		}
	}
}
#endif
#endif
