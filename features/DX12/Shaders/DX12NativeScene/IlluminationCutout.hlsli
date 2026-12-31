#ifndef ILLUMINATION_CUTOUT_HLSLI
#define ILLUMINATION_CUTOUT_HLSLI
#include "Common/IlluminationMaterialFlags.hlsli"
#include "Common/NativeGeometryMasks.hlsli"

ByteAddressBuffer StaticAlpha : register(t2, space2);
ByteAddressBuffer MovingAlpha : register(t3, space2);
ByteAddressBuffer Geometry[kHitGeometrySlots] : register(t0, space1);

float2 UnpackUV(uint bits)
{
	return float2(f16tof32(bits), f16tof32(bits >> 16));
}

HitPart FindPart(ByteAddressBuffer directory, HitInstance instance, uint count, uint primitive)
{
	HitPart part = (HitPart)0;
	part.tint = 1;
	part.textureIndex = kHitNoResource;
	part.glowTexture = kHitNoResource;
	part.responseTexture = kHitNoResource;
	part.responseScales = kHitUnitScales;
	part.maskTexture = kHitNoResource;
	part.physicalOffset = kHitNoResource;
	part.firstLayer = kHitNoResource;
	uint lo = instance.firstPart;
	uint hi = lo + instance.partCount;
	[loop] while (lo < hi)
	{
		const uint mid = lo + (hi - lo) / 2;
		const HitPart candidate = directory.Load<HitPart>(count * sizeof(HitInstance) + mid * sizeof(HitPart));
		if (candidate.firstTriangle <= primitive) {
			part = candidate;
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return part;
}

float2 InterpolateUV(uint3 packedUV, float2 b)
{
	return (1 - b.x - b.y) * UnpackUV(packedUV.x) + b.x * UnpackUV(packedUV.y) + b.y * UnpackUV(packedUV.z);
}

/** @brief Interpolates the texture coordinates of a static or moving hit. Returns false when the surface has none. */
bool SurfaceUV(bool moving, HitInstance instance, HitPart part, uint primitive, float2 barycentrics, out float2 uv)
{
	uv = 0;
	if (instance.geometry == kHitNoResource || !part.hasUV)
		return false;
	uint3 packed;
	if (moving) {
		if (instance.offset == kHitNoResource)
			return false;
		const uint3 indices = Geometry[NonUniformResourceIndex(instance.geometry + 1)].Load3(12 * primitive);
		[unroll] for (uint i = 0; i < 3; ++i)
			packed[i] = MovingDirectory.Load(instance.offset + 4 * indices[i]);
	} else {
		packed = Geometry[NonUniformResourceIndex(instance.geometry)].Load4(16 * (instance.offset + primitive)).yzw;
	}
	uv = InterpolateUV(packed, barycentrics);
	return true;
}

float2 AddressHitUV(float2 uv, uint flags, uint side)
{
	const float edge = 0.5f / side;
	float2 result = frac(uv);
	if (flags & kPhysicalClampU)
		result.x = clamp(uv.x, edge, 1 - edge);
	if (flags & kPhysicalClampV)
		result.y = clamp(uv.y, edge, 1 - edge);
	return result;
}

float CutoutTexel(ByteAddressBuffer tiles, uint offset, uint2 coord)
{
	const uint2 p = coord & (kHitTextureSide - 1);
	const uint index = p.y * kHitTextureSide + p.x;
	const uint word = tiles.Load(offset + (index & ~3u));
	return float((word >> (8u * (index & 3u))) & 255u);
}

bool CutoutSample(ByteAddressBuffer tiles, HitPart part, float2 uv)
{
	const uint offset = tiles.Load(4 * part.textureIndex);
	if (offset == kHitNoResource)
		return false;
	const float2 xy = AddressHitUV(uv, part.addressFlags, kHitTextureSide) * kHitTextureSide - 0.5f;
	const float2 w = frac(xy);
	const uint2 p = uint2(int2(floor(xy)));
	const float alpha = lerp(lerp(CutoutTexel(tiles, offset, p), CutoutTexel(tiles, offset, p + uint2(1, 0)), w.x),
		lerp(CutoutTexel(tiles, offset, p + uint2(0, 1)), CutoutTexel(tiles, offset, p + 1), w.x), w.y);
	return alpha >= part.alphaCutoff;
}

bool AcceptCutout(bool moving, uint index, uint primitive, float2 barycentrics, bool caster = true)
{
	if (index >= (moving ? MovingCount : StaticCount))
		return false;
	const uint address = index * sizeof(HitInstance);
	HitInstance instance;
	HitPart part;
	if (moving) {
		instance = MovingDirectory.Load<HitInstance>(address);
		part = FindPart(MovingDirectory, instance, MovingCount, primitive);
	} else {
		instance = StaticDirectory.Load<HitInstance>(address);
		part = FindPart(StaticDirectory, instance, StaticCount, primitive);
	}
	if (!caster && (part.flags & kIlluminationCasterOnly))
		return false;
	// A single actor BLAS may contain both solid equipment and cutout hair.
	if (!part.alphaCutoff)
		return true;
	float2 uv;
	if (part.textureIndex == kHitNoResource || !SurfaceUV(moving, instance, part, primitive, barycentrics, uv))
		return false;
	if (moving)
		return CutoutSample(MovingAlpha, part, uv);
	return CutoutSample(StaticAlpha, part, uv);
}

#if defined(RTI_PIPELINE)
bool AcceptCutout(uint movingMask, uint primitive, float2 barycentrics)
{
	const bool moving = movingMask != 0;
	return AcceptCutout(moving, moving ? InstanceIndex() : InstanceID(), primitive, barycentrics, (movingMask & kDynamicCaster) != 0);
}
#endif
#endif
