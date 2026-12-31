#ifndef ILLUMINATION_SURFACE_HLSLI
#define ILLUMINATION_SURFACE_HLSLI
#include "Common/IlluminationMaterialFlags.hlsli"
#include "IlluminationCutout.hlsli"

float4 HitTexel(uint tile, uint side, uint2 coord, bool color)
{
	const uint2 p = coord & (side - 1);
	const uint rgba = Atlas.Load(4 * (tile * kHitTextureSide * kHitTextureSide + p.y * side + p.x));
	float4 value = float4((rgba >> uint4(0, 8, 16, 24)) & 255) / 255.0f;
	if (color)
		value.rgb = select(value.rgb <= 0.04045f, value.rgb / 12.92f, pow((value.rgb + 0.055f) / 1.055f, 2.4f));
	return value;
}

float4 SampleHitTile(uint tile, uint side, float2 uv, bool color, uint flags)
{
	const float2 xy = AddressHitUV(uv, flags, side) * side - 0.5f;
	const float2 w = frac(xy);
	const uint2 p = uint2(int2(floor(xy)));
	return lerp(lerp(HitTexel(tile, side, p, color), HitTexel(tile, side, p + uint2(1, 0), color), w.x),
		lerp(HitTexel(tile, side, p + uint2(0, 1), color), HitTexel(tile, side, p + 1, color), w.x), w.y);
}

#if defined(RTI_SURFACE_MATERIALS)
#include "NativeIce.hlsli"

ByteAddressBuffer PrimaryHits : register(t11);
cbuffer PrimaryPolicy : register(b1)
{
	uint HasPrimaryHits;
	uint HasNativeMaterials;
	uint HasDirectInventory;
	uint PhysicalPlanes;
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

static const float kHitSecondaryFootprint = 0.25f;

HitPhysical LoadPhysical(bool moving, HitPart part)
{
	HitPhysical result = (HitPhysical)0;
	if (part.physicalOffset == kHitNoResource) {
		result.normalTexture = result.heightTexture = kHitNoResource;
		result.featureTexture = result.feature2Texture = kHitNoResource;
	} else if (moving) {
		result = MovingDirectory.Load<HitPhysical>(part.physicalOffset);
	} else {
		result = StaticDirectory.Load<HitPhysical>(part.physicalOffset);
	}
	return result;
}

HitPart LoadLayer(bool moving, HitPart part, uint layer)
{
	if (part.firstLayer == kHitNoResource || layer >= kPhysicalLayerCount)
		return part;
	const uint address = part.firstLayer + layer * sizeof(HitPart);
	if (moving)
		return MovingDirectory.Load<HitPart>(address);
	return StaticDirectory.Load<HitPart>(address);
}

float4 SurfaceVertex(bool moving, HitInstance instance, uint primitive, float2 barycentrics, out float4 extra)
{
	extra = 0;
	const uint flags = instance.attributeFlags;
	if (instance.geometry == kHitNoResource || !(flags & (kHitHasColor | kHitHasWeights)))
		return float4(1, 1, 1, 1);
	const uint base = instance.attributes + primitive * HitAttributeStride(flags) + ((flags & kHitHasTangent) ? 4u : 0u);
	const float3 bary = float3(1 - barycentrics.x - barycentrics.y, barycentrics);
	uint3 indices = 0;
	if (moving)
		indices = Geometry[NonUniformResourceIndex(instance.geometry + 1)].Load3(12 * primitive);
	float4 result = 0;
	[unroll] for (uint i = 0; i < 3; ++i)
	{
		uint2 data = 0;
		if (moving) {
			data = MovingDirectory.Load2(instance.attributes + 8 * indices[i]);
		} else if (flags & kHitHasWeights) {
			data = Geometry[NonUniformResourceIndex(instance.geometry)].Load2(base + 8 * i);
		} else {
			data.x = Geometry[NonUniformResourceIndex(instance.geometry)].Load(base + 4 * i);
		}
		result += float4((data.x >> uint4(0, 8, 16, 24)) & 255) * (bary[i] / 255.0f);
		extra += float4((data.y >> uint4(0, 8, 16, 24)) & 255) * (bary[i] / 255.0f);
	}
	return result;
}

float4 LocalTangent(bool moving, HitInstance instance, uint primitive)
{
	if (instance.geometry == kHitNoResource)
		return 0;
	if (!moving) {
		if (!(instance.attributeFlags & kHitHasTangent))
			return 0;
		const uint packed = Geometry[NonUniformResourceIndex(instance.geometry)].Load(
			instance.attributes + primitive * HitAttributeStride(instance.attributeFlags));
		if (packed == 0)
			return 0;
		return float4(float3((packed >> uint3(0, 10, 20)) & 1023) * (2.0f / 1023.0f) - 1, (packed >> 30) == 1 ? 1 : -1);
	}
	if (instance.offset == kHitNoResource)
		return 0;
	const uint3 indices = Geometry[NonUniformResourceIndex(instance.geometry + 1)].Load3(12 * primitive);
	float3 positions[3];
	float2 uv[3];
	[unroll] for (uint i = 0; i < 3; ++i)
	{
		positions[i] = asfloat(Geometry[NonUniformResourceIndex(instance.geometry)].Load3(12 * indices[i]));
		uv[i] = UnpackUV(MovingDirectory.Load(instance.offset + 4 * indices[i]));
	}
	const float2 a = uv[1] - uv[0], b = uv[2] - uv[0];
	const float det = a.x * b.y - a.y * b.x;
	const float3 tangent = (positions[1] - positions[0]) * b.y - (positions[2] - positions[0]) * a.y;
	if (abs(det) < EPSILON_DIVISION_FINE || !(dot(tangent, tangent) > EPSILON_LENGTH_SQ_DEGENERATE))
		return 0;
	return float4(normalize(tangent) * sign(det), sign(det));
}

float4 SampleMaterial(HitTexture material, bool mapped, float2 uv, float footprint, bool color, uint flags)
{
	const float4 mean = float4(material.average, material.averageAlpha);
	if (!mapped || footprint >= 1)
		return mean;
	[branch] if (material.detailTile != kHitNoResource && footprint < kHitSecondaryFootprint) {
		const float4 detail = SampleHitTile(material.detailTile, material.side, uv, color, flags);
		if (footprint <= 0)
			return detail;
		if (material.tile == kHitNoResource)
			return lerp(detail, mean, footprint / kHitSecondaryFootprint);
		return lerp(detail, SampleHitTile(material.tile, kHitTextureSide, uv, color, flags), footprint / kHitSecondaryFootprint);
	}
	if (material.tile == kHitNoResource)
		return mean;
	const float level = saturate((footprint - kHitSecondaryFootprint) / (1 - kHitSecondaryFootprint));
	return lerp(SampleHitTile(material.tile, kHitTextureSide, uv, color, flags), mean, level);
}

float3 MaterialTexel(uint index, bool moving, bool mapped, float2 uv, float footprint, uint flags)
{
	const HitTexture material = Textures[index + (moving ? StaticTextures : 0)];
	return SampleMaterial(material, mapped, uv, footprint, true, flags).rgb;
}

float4 MaterialMap(uint index, bool moving, bool mapped, float2 uv, float footprint, float4 fallback, uint flags)
{
	if (index == kHitNoResource)
		return fallback;
	const HitTexture material = Textures[index + (moving ? StaticTextures : 0)];
	if (material.averageAlpha < 0)
		return fallback;
	return SampleMaterial(material, mapped, uv, footprint, false, flags);
}

bool ReadResponse(HitPart part, bool moving, bool mapped, float2 uv, float footprint, out float4 response)
{
	response = MaterialMap(part.responseTexture, moving, mapped, uv, footprint, float4(-1, 0, 0, 0), part.addressFlags);
	if (response.r < 0)
		return false;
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
		MaterialTexel(part.textureIndex, moving, mapped, uv, footprint, part.addressFlags));
	result.emission = part.emission;
	if (any(result.emission > 0)) {
		if (part.glowTexture != kHitNoResource)
			result.emission *= MaterialTexel(part.glowTexture, moving, mapped, uv, footprint, part.addressFlags);
		if (!(part.flags & kIlluminationSelfLit) && part.responseTexture == kHitNoResource)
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
