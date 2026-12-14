#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Core/Collision/ActorCollision.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
cbuffer Paint : register(b0)
{
	float4 OriginRange, Facing, CameraOffset, BrushSettings, TextureTransform;
	uint4 Surface;
	uint AlphaFunction;
	float AlphaThreshold, MaterialAlpha, Padding;
};
cbuffer CoatingParameters : register(b4)
{
	float Delta, BloodLifetime, SnowLifetime, CoatingPadding;
	uint BloodEnabled, SnowEnabled, CoatingRoute;
	float Time;
	float4 WaterField;
};
#include "ScreenSpacePhysicalParticles/Actors/ActorCapsuleCoordinates.hlsli"
#include "ScreenSpacePhysicalParticles/Actors/ActorLookupBindings.hlsli"
#include "ScreenSpacePhysicalParticles/Actors/ActorSurfaceRecord.hlsli"
struct Fragment
{
	float4 Position: SV_POSITION;
	nointerpolation float3 P0: TEXCOORD0;
	nointerpolation float3 P1: TEXCOORD1;
	nointerpolation float3 P2: TEXCOORD2;
	nointerpolation float2 UV0: TEXCOORD3;
	nointerpolation float2 UV1: TEXCOORD4;
	nointerpolation float2 UV2: TEXCOORD5;
	nointerpolation float2 Material0: TEXCOORD6;
	nointerpolation float2 Material1: TEXCOORD7;
	nointerpolation float2 Material2: TEXCOORD8;
};
#ifdef LOOKUPGS
#	include "ScreenSpacePhysicalParticles/Actors/ActorGeneratedUV.hlsli"
[maxvertexcount(8)] void CaptureGS(triangle CoatingReferenceVertex v[3], uint primitive : SV_PrimitiveID, inout TriangleStream<Fragment> output) {
	SSPPActorCapsule c = SSPPLoadCapsule(Surface.w, Surface.z);
	float3x3 basis = Basis(c);
	float3 center = (c.PointA + c.PointB) * .5;
	Fragment o;
	o.P0 = mul(basis, v[0].Position.xyz - center);
	o.P1 = mul(basis, v[1].Position.xyz - center);
	o.P2 = mul(basis, v[2].Position.xyz - center);
	float3 crossProduct = cross(o.P1 - o.P0, o.P2 - o.P0);
	if (dot(crossProduct, crossProduct) < EPSILON_WEIGHT_SUM || c.Radius <= 0)
		return;
	o.UV0 = GeneratedCoatingUV(primitive, v[0].Position.xyz);
	o.UV1 = GeneratedCoatingUV(primitive, v[1].Position.xyz);
	o.UV2 = GeneratedCoatingUV(primitive, v[2].Position.xyz);
	o.Material0 = v[0].UV;
	o.Material1 = v[1].UV;
	o.Material2 = v[2].UV;
	float3 lo = min(o.P0, min(o.P1, o.P2)), hi = max(o.P0, max(o.P1, o.P2));
	float h = length(c.PointB - c.PointA) * .5, radius = c.Radius;
	float3 nearest = clamp(float3(0, 0, 0), lo, hi);
	float reach = radius + (c.FrameReference.w > 0 ? CoatingCapsuleReferencePad : CoatingCapsuleFallbackPad);
	if (length(float3(nearest.xy, max(abs(nearest.z) - h, 0))) > reach)
		return;
	float midpoint = atan2(lo.y + hi.y, lo.x + hi.x) / 6.28318530718 + .5;
	float2 lower = float2(1e10, 1), upper = float2(-1e10, 0);
	[unroll] for (uint corner = 0; corner < 8; ++corner)
	{
		float3 p = float3((corner & 1) ? hi.x : lo.x, (corner & 2) ? hi.y : lo.y, (corner & 4) ? hi.z : lo.z);
		float2 q = CapsuleUV(p, h, radius);
		q.x = midpoint + frac(q.x - midpoint + .5) - .5;
		lower = min(lower, q);
		upper = max(upper, q);
	}
	lower.y = min(lower.y, CapsuleUV(float3(nearest.xy, lo.z), h, radius).y);
	upper.y = max(upper.y, CapsuleUV(float3(nearest.xy, hi.z), h, radius).y);
	if (all(lo.xy <= 0) && all(hi.xy >= 0)) {
		lower.x = 0;
		upper.x = 1;
	}
	float2 pixel = 1.0 / float2(SSPP_LOOKUP_WIDTH, SSPP_LOOKUP_HEIGHT);
	lower -= pixel;
	upper += pixel;
	if (upper.x - lower.x >= 1) {
		lower.x = 0;
		upper.x = 1;
	} else {
		float shift = floor(lower.x);
		lower.x -= shift;
		upper.x -= shift;
	}
	[unroll] for (uint wrap = 0; wrap < 2; ++wrap)
	{
		if (wrap && upper.x <= 1)
			break;
		[unroll] for (uint vertex = 0; vertex < 4; ++vertex)
		{
			float2 q = float2((vertex & 1) ? upper.x : lower.x, (vertex & 2) ? upper.y : lower.y);
			q.x -= wrap;
			o.Position = float4(q * float2(2, -2) + float2(-1, 1), 0, 1);
			output.Append(o);
		}
		output.RestartStrip();
	}
}
#endif
#ifdef LOOKUPPS
Texture2D<float4> Diffuse : register(t0);
SamplerState LinearWrap : register(s0);
uint CapturePS(Fragment input, out float depth : SV_Depth) : SV_Target
{
	SSPPActorCapsule capsule = SSPPLoadCapsule(Surface.w, Surface.z);
	float3 origin, direction;
	CapsuleRay(CapsulePixelUV((uint2)input.Position.xy), length(capsule.PointB - capsule.PointA) * .5, capsule.Radius, origin, direction);
	float3 e1 = input.P1 - input.P0, e2 = input.P2 - input.P0;
	float3 p = cross(direction, e2);
	float determinant = dot(e1, p);
	if (abs(determinant) < EPSILON_DIVISION_FINE)
		discard;
	float3 t = origin - input.P0, q = cross(t, e1);
	float2 bary = float2(dot(t, p), dot(direction, q)) / determinant;
	float distance = dot(e2, q) / determinant;
	float reach = capsule.Radius + (capsule.FrameReference.w > 0 ? CoatingCapsuleReferencePad : CoatingCapsuleFallbackPad);
	if (any(bary < 0) || bary.x + bary.y > 1 || distance <= 0 || distance > reach)
		discard;
	float3 weights = float3(1 - bary.x - bary.y, bary);
	float3 local = origin + direction * distance;
	float3 world = mul(local, Basis(capsule)) + (capsule.PointA + capsule.PointB) * .5;
	float own = distance / capsule.Radius;
	bool owned = true;
	[loop] for (uint cap = 0; cap < min(SSPPLoadActor(Surface.w).CapsuleCount, (uint)SSPP_ACTOR_CAPSULES); ++cap)
	{
		SSPPActorCapsule c = SSPPLoadCapsule(Surface.w, cap);
		if (c.Radius <= 0 || cap == Surface.z)
			continue;
		float3 axis = c.PointB - c.PointA;
		float along = saturate(dot(world - c.PointA, axis) / max(dot(axis, axis), EPSILON_DIVISION_FINE));
		if (length(world - lerp(c.PointA, c.PointB, along)) / c.Radius < own * .85)
			owned = false;
	}
	if (!owned)
		discard;
	float2 uv = input.UV0 * weights.x + input.UV1 * weights.y + input.UV2 * weights.z;
	if (AlphaFunction) {
		float2 material = input.Material0 * weights.x + input.Material1 * weights.y + input.Material2 * weights.z;
		float a = Diffuse.SampleLevel(LinearWrap, material * TextureTransform.xy + TextureTransform.zw, 0).a * MaterialAlpha;
		bool ok = AlphaFunction == 1 ? a < AlphaThreshold : AlphaFunction == 2 ? a == AlphaThreshold :
		                                                AlphaFunction == 3     ? a <= AlphaThreshold :
		                                                AlphaFunction == 4     ? a > AlphaThreshold :
		                                                AlphaFunction == 5     ? a != AlphaThreshold :
		                                                AlphaFunction == 6     ? a >= AlphaThreshold :
		                                                                         false;
		if (!ok)
			discard;
	}
	// Reversed radial depth (larger = closer to outer clothing) is temporary build data.
	depth = 1 - distance / reach;
	return any(uv < 0) || any(uv >= 1) ? 0 : PackPaintLocation(uv, Surface.x);
}
#endif
struct Brush
{
	float4 PositionRadius, NormalDepth, AmountType;
};
#if defined(PACKLOOKUP) || defined(PAINTLOOKUP)
#	ifdef PAINTLOOKUP
StructuredBuffer<SSPPParticleExitEvent> Events : register(t2);
RWByteAddressBuffer Counts : register(u3);
#	else
StructuredBuffer<SSPPParticleExitEvent> Events : register(t0);
RWByteAddressBuffer Counts : register(u2);
RWStructuredBuffer<Brush> Brushes : register(u0);
#	endif
RWStructuredBuffer<uint> Counters : register(u7);
bool BuildBrush(uint indexIn, uint eventCount, out Brush b, out uint index)
{
	b = (Brush)0;
	index = 0;
	if (indexIn >= eventCount)
		return false;
	SSPPParticleExitEvent e = Events[indexIn];
	if (e.EventRoute != CoatingRoute || e.SurfaceGeneration < 1 || e.SurfaceGeneration > SSPP_ACTOR_CAPSULES || e.EventPayloadID > 1 ||
		!all(isfinite(e.Position)) || !all(isfinite(e.SurfaceNormal)) || !isfinite(e.Radius) || e.Radius <= 0 || !isfinite(e.Amount) || e.Amount <= 0 ||
		dot(e.SurfaceNormal, e.SurfaceNormal) < .5 || (e.EventPayloadID == 0 ? BloodEnabled == 0 : SnowEnabled == 0))
		return false;
	uint actor = 0;
	[loop] for (; actor < SSPP_ACTOR_COLLISION_ACTORS; ++actor) if (SSPPLoadActor(actor).Identity == e.SurfaceSlot) break;
	if (actor == SSPP_ACTOR_COLLISION_ACTORS)
		return false;
	uint cap = e.SurfaceGeneration - 1;
	SSPPActorCapsule c = SSPPLoadCapsule(actor, cap);
	if (c.Radius <= 0)
		return false;
	Counts.InterlockedAdd(0, 1, index);
	if (index >= 128) {
		Counts.InterlockedAdd(4, 1);
		return false;
	}
	b.PositionRadius = float4(CapsulePoint(e.Position, c), e.Radius * (e.EventPayloadID == 1 ? BrushSettings.x : 1));
	b.NormalDepth = float4(normalize(mul(Basis(c), e.SurfaceNormal)), BrushSettings.y);
	b.AmountType = float4(saturate(e.Amount), e.EventPayloadID, e.Variation, actor * SSPP_ACTOR_CAPSULES + cap);
	InterlockedAdd(Counters[SSPPEventsConsumedCounterBase + SSPPDispatchRoute], 1);
	return true;
}
#	ifdef PACKLOOKUP
[numthreads(64, 1, 1)] void Pack(uint3 id : SV_DispatchThreadID) {
	if (id.x == 0) {
		Counts.Store(12, 1);
		Counts.Store(16, 1);
	}
	Brush b;
	uint index;
	if (!BuildBrush(id.x, min(Counters[SSPPEventCountCounter], SSPPEventCapacity), b, index))
		return;
	Brushes[index] = b;
	Counts.InterlockedMax(8, index + 1);
}
#	endif
#endif
#if defined(MAPLOOKUP) || defined(PAINTLOOKUP)
Texture2DArray<uint> Lookup : register(t0);
#	ifdef MAPLOOKUP
StructuredBuffer<Brush> Brushes : register(t2);
#	endif
Texture2D<float4> Pigment : register(t4);
StructuredBuffer<ActorSurfaceRecord> PaintSurfaces : register(t3);
SamplerState LinearWrap : register(s0);
RWStructuredBuffer<uint2> Deposits : register(u0);
RWStructuredBuffer<uint> Activity : register(u1);
RWTexture2DArray<uint> Attachments : register(u2);
void PaintTexel(Brush b, float3 p, float3 normal, float3 extent, uint2 uv, uint slot, uint cap, float2 worldUVSize)
{
	float blood = 0, snow = 0;
	float3 d = (p - b.PositionRadius.xyz) * extent;
	float along = dot(d, b.NormalDepth.xyz);
	float3 tangent = d - along * b.NormalDepth.xyz;
	float r2 = dot(tangent, tangent) / (b.PositionRadius.w * b.PositionRadius.w), alignment = dot(normal, b.NormalDepth.xyz);
	if (along < -b.NormalDepth.w || along > 12 || (b.AmountType.y == 1 && r2 >= 1) || (b.AmountType.y == 0 && abs(alignment) < .15))
		return;
	float texelArea = max(worldUVSize.x * worldUVSize.y / 16384.0, EPSILON_DIVISION);
	float footprint = saturate(1.57079632679 * b.PositionRadius.w * b.PositionRadius.w / texelArea);
	if (b.AmountType.y == 1)
		footprint = max(footprint, .75f);
	float coverage = saturate(1 - r2) * b.AmountType.x * footprint;
	if (b.AmountType.y == 1) {
		snow = 1 - (1 - snow) * (1 - coverage);
	} else {
		float3 axis = abs(b.NormalDepth.z) < .9 ? float3(0, 0, 1) : float3(1, 0, 0);
		float3 right = normalize(cross(axis, b.NormalDepth.xyz)), up = cross(b.NormalDepth.xyz, right);
		float2 mark = float2(dot(tangent, right), dot(tangent, up)) / b.PositionRadius.w * .5 + .5;
		uint cell = min((uint)(frac(b.AmountType.z) * 25), 24u);
		if (any(mark < 0) || any(mark > 1))
			return;
		float shape = Pigment.SampleLevel(LinearWrap, (float2(cell % 5, cell / 5) + clamp(mark, .125, .875)) / 5, 0).a;
		coverage = shape * b.AmountType.x * footprint;
		blood = 1 - (1 - blood) * (1 - coverage);
	}
	if (blood + snow <= 0)
		return;
	uint3 coordinate = (uint3)round(saturate(p * .5 + .5) * 511);
	Attachments[uint3(uv, slot)] = coordinate.x | (coordinate.y << 9) | (coordinate.z << 18) | (cap << 27);
	uint target = slot * 16384 + uv.x + uv.y * 128;
	if (b.AmountType.y == 1)
		InterlockedMax(Deposits[target].y, (uint)round(snow * 65535));
	else
		InterlockedMax(Deposits[target].x, (uint)round(blood * 65535));
	uint tile = slot * 16 + uv.x / 32 + (uv.y / 32) * 4;
	if ((Activity[tile] & 2) == 0)
		InterlockedOr(Activity[tile], 2);
}
void PaintBrush(Brush b, uint3 thread)
{
	uint actor = (uint)b.AmountType.w / SSPP_ACTOR_CAPSULES, cap = (uint)b.AmountType.w % SSPP_ACTOR_CAPSULES;
	uint layer = ActorLookupSlot(actor, cap);
	if (layer == 0xffffffff)
		return;
	SSPPActorCapsule capsule = SSPPLoadCapsule(actor, cap);
	float3 extent = Extent(capsule), center = b.PositionRadius.xyz * extent;
	float3 axis = abs(b.NormalDepth.z) < .9 ? float3(0, 0, 1) : float3(1, 0, 0);
	float3 right = normalize(cross(axis, b.NormalDepth.xyz)), up = cross(b.NormalDepth.xyz, right);
	float2 jitter = frac(b.AmountType.z * float2(173.31, 97.17));
	float2 offset = ((thread.xy + jitter) / 8 * 2 - 1) * b.PositionRadius.w;
	if (all(thread.xy == 0))
		offset = 0;
	float3 sample = center + right * offset.x + up * offset.y;
	uint2 pixel = CapsulePixel(sample, capsule);
	uint entry = Lookup.Load(int4(pixel, layer, 0));
	if (entry == 0)
		return;
	uint mesh = PaintMesh(entry), slot = ActorPaintSlot(actor, mesh);
	if (slot >= SSPP_COATING_SURFACES)
		return;
	float2 worldUVSize = PaintSurfaces[slot].WorldUVSize.xy;
	float3 origin, normal;
	CapsuleRay(CapsulePixelUV(pixel), length(capsule.PointB - capsule.PointA) * .5, capsule.Radius, origin, normal);
	float3 position = (origin + normal * capsule.Radius) / extent;
	float2 uv = PaintUV(entry);
	uint2 centerUV = min((uint2)(uv * 128), 127u);
	if (all(thread.xy == 0))
		PaintTexel(b, b.PositionRadius.xyz, b.NormalDepth.xyz, extent, centerUV, slot, cap, worldUVSize);
	uint2 xp = uint2((pixel.x + 1) % SSPP_LOOKUP_WIDTH, pixel.y), yp = uint2(pixel.x, min(pixel.y + 1, SSPP_LOOKUP_HEIGHT - 1));
	uint ex = Lookup.Load(int4(xp, layer, 0)), ey = Lookup.Load(int4(yp, layer, 0));
	float2 dx = PaintUV(ex) - uv, dy = PaintUV(ey) - uv;
	float determinant = dx.x * dy.y - dx.y * dy.x;
	if (ex == 0 || ey == 0 || PaintMesh(ex) != mesh || PaintMesh(ey) != mesh || abs(determinant) < EPSILON_WEIGHT_SUM || any(abs(dx) > .1) || any(abs(dy) > .1)) {
		PaintTexel(b, position, normal, extent, centerUV, slot, cap, worldUVSize);
		return;
	}
	float3 ox, nx, oy, ny;
	CapsuleRay(CapsulePixelUV(xp), length(capsule.PointB - capsule.PointA) * .5, capsule.Radius, ox, nx);
	CapsuleRay(CapsulePixelUV(yp), length(capsule.PointB - capsule.PointA) * .5, capsule.Radius, oy, ny);
	float3 px = (ox + nx * capsule.Radius) / extent - position, py = (oy + ny * capsule.Radius) / extent - position;
	int2 radiusUV = (int2)clamp(ceil((abs(dx) + abs(dy)) * 128), 1, 4);
	[loop] for (int y = -radiusUV.y; y <= radiusUV.y; ++y)[loop] for (int x = -radiusUV.x; x <= radiusUV.x; ++x)
	{
		int2 target = (int2)centerUV + int2(x, y);
		if (any(target < 0) || any(target >= 128))
			continue;
		float2 delta = (target + .5) / 128.0 - uv;
		float2 cell = float2(delta.x * dy.y - delta.y * dy.x, dx.x * delta.y - dx.y * delta.x) / determinant;
		if (any(cell < 0) || any(cell > 1))
			continue;
		PaintTexel(b, position + px * cell.x + py * cell.y, normal, extent, (uint2)target, slot, cap, worldUVSize);
	}
	PaintTexel(b, position, normal, extent, centerUV, slot, cap, worldUVSize);
}

#	ifdef MAPLOOKUP
[numthreads(8, 8, 1)] void Map(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	PaintBrush(Brushes[group.x], thread);
}
#	else
groupshared Brush EventBrushes[64];
groupshared uint ValidBrushes[64], EventCount;
RWStructuredBuffer<uint> LastProduced : register(u4);
[numthreads(8, 8, 1)] void Paint(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	uint lane = thread.x + thread.y * 8;
	if (lane == 0) {
		uint produced = Counters[SSPPEventsProducedCounterBase + CoatingRoute];
		EventCount = produced == LastProduced[group.x] ? 0 : min(Counters[SSPPEventCountCounter], SSPPEventCapacity);
		LastProduced[group.x] = produced;
	}
	GroupMemoryBarrierWithGroupSync();
	uint count = EventCount;
	if (group.x >= count)
		return;
	[loop] for (uint batch = 0; batch * 8192 + group.x < count; ++batch)
	{
		uint index;
		Brush brush;
		bool valid = BuildBrush(batch * 8192 + lane * 128 + group.x, count, brush, index);
		ValidBrushes[lane] = valid;
		if (valid)
			EventBrushes[lane] = brush;
		GroupMemoryBarrierWithGroupSync();
		uint length = min(64u, (count - batch * 8192 - group.x + 127) / 128);
		[loop] for (uint i = 0; i < length; ++i)
		{
			if (ValidBrushes[i]) {
				PaintBrush(EventBrushes[i], thread);
				GroupMemoryBarrierWithGroupSync();
			}
		}
		GroupMemoryBarrierWithGroupSync();
	}
}
#	endif
#endif
