#ifndef NATIVE_SHADOW_RECEIVER_HLSLI
#define NATIVE_SHADOW_RECEIVER_HLSLI

static const uint NativeReceiverInvalid = 0xffffffffu;
static const uint NativeGeometryOpaque = 1u, NativeGeometryAlphaTest = 2u, NativeGeometryVertexAlpha = 4u;
static const uint NativeGeometryClampU = 8u, NativeGeometryClampV = 16u, NativeGeometryReceiver = 32u, NativeGeometryCaster = 64u;
static const uint NativeReceiverMask = 1u, NativeCasterMask = 2u;
static const uint NativeTraceMiss = 0u, NativeTraceHit = 1u, NativeTraceInvalid = 2u;

// Mirrors ReceiverGeometry::Record. The owning snapshot supplies identical
// table indices in the DXR instances. Opaque triangles use hardware admission.
struct NativeGeometryRecord
{
	uint vertexOffset, indexOffset, indexCount, vertexCount;
	uint identityLow, identityHigh, room, flags;
	uint alphaWordOffset, alphaWidth, alphaHeight, alphaCompare;
	float4 uvTransform;
	float materialAlpha, alphaThreshold;
	uint reserved0, reserved1;
};

struct NativeReceiver
{
	float3 position;
	float distance;
	float3 normal;
	uint status;
	uint2 identity;
	uint primitive;
	uint room;
	uint flags;
};

StructuredBuffer<NativeGeometryRecord> NativeGeometryRecords : register(t4);
StructuredBuffer<float3> NativeGeometryPositions : register(t5);
StructuredBuffer<float3> NativeGeometryAttributes : register(t6);
StructuredBuffer<uint> NativeGeometryIndices : register(t7);
StructuredBuffer<uint> NativeGeometryAlpha : register(t8);

bool NativeLoadGeometry(uint base, uint instance, uint primitive, out NativeGeometryRecord record, out uint3 vertices)
{
	record = (NativeGeometryRecord)0;
	vertices = 0;
	uint count, stride;
	NativeGeometryRecords.GetDimensions(count, stride);
	if (base >= count || instance >= count - base)
		return false;
	record = NativeGeometryRecords[base + instance];
	if (primitive >= record.indexCount / 3u)
		return false;
	NativeGeometryIndices.GetDimensions(count, stride);
	uint first = primitive * 3u;
	if (record.indexOffset >= count || first >= count - record.indexOffset || count - record.indexOffset - first < 3u)
		return false;
	first += record.indexOffset;
	uint3 local = uint3(NativeGeometryIndices[first], NativeGeometryIndices[first + 1u], NativeGeometryIndices[first + 2u]);
	if (any(local >= record.vertexCount))
		return false;
	NativeGeometryPositions.GetDimensions(count, stride);
	if (record.vertexOffset >= count || any(local >= count - record.vertexOffset))
		return false;
	vertices = local + record.vertexOffset;
	return true;
}

bool NativeAlphaPass(float value, float threshold, uint op)
{
	switch (op) {
	case 0u: return true;
	case 1u: return value < threshold;
	case 2u: return value == threshold;
	case 3u: return value <= threshold;
	case 4u: return value > threshold;
	case 5u: return value != threshold;
	case 6u: return value >= threshold;
	default: return false;
	}
}

int NativeAlphaAddress(int index, int size, bool clamped)
{
	if (clamped)
		return clamp(index, 0, size - 1);
	return (index % size + size) % size;
}

float NativeAlphaTexel(NativeGeometryRecord record, int2 pixel)
{
	pixel.x = NativeAlphaAddress(pixel.x, int(record.alphaWidth), (record.flags & NativeGeometryClampU) != 0u);
	pixel.y = NativeAlphaAddress(pixel.y, int(record.alphaHeight), (record.flags & NativeGeometryClampV) != 0u);
	uint texel = uint(pixel.y) * record.alphaWidth + uint(pixel.x);
	uint word = NativeGeometryAlpha[record.alphaWordOffset + texel / 4u];
	return float((word >> ((texel & 3u) * 8u)) & 255u) / 255.0f;
}

// Returns NativeTraceInvalid for missing opacity data, not a transparent hit.
uint NativeAdmitTriangle(uint base, uint instance, uint primitive, float2 barycentric, uint requiredFlag)
{
	NativeGeometryRecord record;
	uint3 vertices;
	if (!NativeLoadGeometry(base, instance, primitive, record, vertices))
		return NativeTraceInvalid;
	if ((record.flags & requiredFlag) == 0u)
		return NativeTraceMiss;
	if ((record.flags & NativeGeometryOpaque) != 0u)
		return NativeTraceHit;
	if ((record.flags & NativeGeometryAlphaTest) == 0u || record.alphaWidth == 0u || record.alphaHeight == 0u ||
		record.alphaWidth > 16384u || record.alphaHeight > 16384u ||
		record.alphaHeight > 0xffffffffu / record.alphaWidth)
		return NativeTraceInvalid;
	uint count, stride;
	NativeGeometryAttributes.GetDimensions(count, stride);
	if (any(vertices >= count))
		return NativeTraceInvalid;
	NativeGeometryAlpha.GetDimensions(count, stride);
	uint lastWord = (record.alphaWidth * record.alphaHeight - 1u) / 4u;
	if (record.alphaWordOffset >= count || lastWord >= count - record.alphaWordOffset)
		return NativeTraceInvalid;
	float3 bary = float3(1.0f - barycentric.x - barycentric.y, barycentric);
	float3 attr = NativeGeometryAttributes[vertices.x] * bary.x +
		NativeGeometryAttributes[vertices.y] * bary.y + NativeGeometryAttributes[vertices.z] * bary.z;
	float2 uv = attr.xy * record.uvTransform.xy + record.uvTransform.zw;
	if (!all(isfinite(uv)) || !isfinite(attr.z))
		return NativeTraceInvalid;
	uv.x = (record.flags & NativeGeometryClampU) != 0u ? saturate(uv.x) : frac(uv.x);
	uv.y = (record.flags & NativeGeometryClampV) != 0u ? saturate(uv.y) : frac(uv.y);
	float2 texel = uv * float2(record.alphaWidth, record.alphaHeight) - 0.5f;
	int2 pixel = int2(floor(texel));
	float2 f = frac(texel);
	float a = lerp(NativeAlphaTexel(record, pixel), NativeAlphaTexel(record, pixel + int2(1, 0)), f.x);
	float b = lerp(NativeAlphaTexel(record, pixel + int2(0, 1)), NativeAlphaTexel(record, pixel + int2(1, 1)), f.x);
	float opacity = lerp(a, b, f.y) * record.materialAlpha;
	if ((record.flags & NativeGeometryVertexAlpha) != 0u)
		opacity *= attr.z;
	return NativeAlphaPass(opacity, record.alphaThreshold, record.alphaCompare) ? NativeTraceHit : NativeTraceMiss;
}

bool NativeMakePrimaryRay(uint2 pixel, uint2 size, float4x4 inverseProjection, float4x4 inverseView,
	float3 positionAdjust, float nearDistance, float farDistance, out RayDesc ray)
{
	ray.Origin = 0.0f;
	ray.Direction = 0.0f;
	ray.TMin = 0.0f;
	ray.TMax = 0.0f;
	if (any(size == 0u) || any(pixel >= size) || nearDistance < 0.0f || farDistance <= nearDistance)
		return false;
	float2 clip = 2.0f * (float2(pixel) + 0.5f) / float2(size) - 1.0f;
	clip.y = -clip.y;
	float4 view = mul(inverseProjection, float4(clip, 0.5f, 1.0f));
	float4 origin = mul(inverseView, float4(0, 0, 0, 1));
	if (!all(isfinite(view)) || !all(isfinite(origin)) || abs(view.w) < 1e-8f || abs(origin.w) < 1e-8f)
		return false;
	float3 direction = mul((float3x3)inverseView, view.xyz / view.w);
	float d2 = dot(direction, direction);
	if (!isfinite(d2) || d2 <= 1e-12f)
		return false;
	ray.Origin = origin.xyz / origin.w + positionAdjust;
	ray.Direction = direction * rsqrt(d2);
	ray.TMin = nearDistance;
	ray.TMax = farDistance;
	return all(isfinite(ray.Origin));
}

NativeReceiver NativeTraceOneReceiver(RaytracingAccelerationStructure scene, uint tableBase, RayDesc ray)
{
	NativeReceiver result = (NativeReceiver)0;
	result.status = NativeTraceMiss;
	result.room = NativeReceiverInvalid;
	RayQuery<RAY_FLAG_NONE> query;
	query.TraceRayInline(scene, RAY_FLAG_NONE, NativeReceiverMask, ray);
	bool invalid = false;
	while (query.Proceed()) {
		if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		uint admission = NativeAdmitTriangle(tableBase, query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
			query.CandidateTriangleBarycentrics(), NativeGeometryReceiver);
		if (admission == NativeTraceHit)
			query.CommitNonOpaqueTriangleHit();
		else if (admission == NativeTraceInvalid)
			invalid = true;
	}
	if (invalid) {
		result.status = NativeTraceInvalid;
		return result;
	}
	if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
		return result;
	NativeGeometryRecord record;
	uint3 vertices;
	uint primitive = query.CommittedPrimitiveIndex();
	if (!NativeLoadGeometry(tableBase, query.CommittedInstanceID(), primitive, record, vertices) ||
		(record.flags & NativeGeometryReceiver) == 0u) {
		result.status = NativeTraceInvalid;
		return result;
	}
	float3x4 transform = query.CommittedObjectToWorld3x4();
	float3 a = mul(transform, float4(NativeGeometryPositions[vertices.x], 1.0f));
	float3 b = mul(transform, float4(NativeGeometryPositions[vertices.y], 1.0f));
	float3 c = mul(transform, float4(NativeGeometryPositions[vertices.z], 1.0f));
	float3 normal = cross(b - a, c - a);
	float n2 = dot(normal, normal);
	float t = query.CommittedRayT();
	if (!isfinite(n2) || n2 <= 1e-12f || !isfinite(t)) {
		result.status = NativeTraceInvalid;
		return result;
	}
	normal *= rsqrt(n2);
	result.normal = dot(normal, ray.Direction) > 0.0f ? -normal : normal;
	result.distance = t;
	result.position = ray.Origin + t * ray.Direction;
	result.identity = uint2(record.identityLow, record.identityHigh);
	result.primitive = primitive;
	result.room = record.room;
	result.flags = record.flags;
	result.status = all(isfinite(result.position)) ? NativeTraceHit : NativeTraceInvalid;
	return result;
}

NativeReceiver NativeTraceClosestReceiver(RaytracingAccelerationStructure scene, uint sceneBase,
	RaytracingAccelerationStructure dynamicScene, uint dynamicBase, bool hasDynamic, RayDesc ray)
{
	NativeReceiver world = NativeTraceOneReceiver(scene, sceneBase, ray);
	if (!hasDynamic || world.status == NativeTraceInvalid)
		return world;
	NativeReceiver moving = NativeTraceOneReceiver(dynamicScene, dynamicBase, ray);
	if (moving.status == NativeTraceInvalid)
		return moving;
	if (moving.status == NativeTraceHit && (world.status != NativeTraceHit || moving.distance < world.distance))
		return moving;
	return world;
}

uint NativeTraceGeometryOcclusion(RaytracingAccelerationStructure scene, uint tableBase, RayDesc ray)
{
	RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
	query.TraceRayInline(scene, RAY_FLAG_NONE, NativeCasterMask, ray);
	bool invalid = false;
	while (query.Proceed()) {
		if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		uint admission = NativeAdmitTriangle(tableBase, query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
			query.CandidateTriangleBarycentrics(), NativeGeometryCaster);
		if (admission == NativeTraceHit)
			query.CommitNonOpaqueTriangleHit();
		else if (admission == NativeTraceInvalid)
			invalid = true;
	}
	if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
		return NativeTraceHit;
	return invalid ? NativeTraceInvalid : NativeTraceMiss;
}

#endif
