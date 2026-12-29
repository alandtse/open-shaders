#define GRASS_INSTANCE_LIGHTING
#define PHYSSKY_CACHED_DIRLIGHT_TR
#define SKYLIGHTING_SETTINGS_REGISTER b7

#include "Common/GrassInstance.hlsli"
#include "Common/GrassWindResponse.hlsli"
#include "Common/ReverseZ.hlsli"

#ifdef GRASS_COLLISION
#	include "GrassCollision/GrassCollisionField.hlsli"
#endif
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/WaterHeight.hlsli"

cbuffer CullParams : register(b0)
{
	float4 FrustumPlanes[12];

	uint EyeCount;
	float3 _padEye;

	// PerFrame uses the light's camera during shadow passes, so retain the main camera's projection here.
	float4 CameraViewProj[8];
	float4 CameraPos[2];

	float _pad0;
	float FullDetailPixelSize;
	float LODMinKeep;
	float LODFadeBand;

	float MeshCostBias;
	float ProjScale;
	float MaxDistSq;
	uint EdgeFadeEnabled;

	float AlphaParam1;
	float AlphaParam2;  // Base grass render distance.
	float FadeNow;
	float FadeInTimeRcp;

	float InvisibleFadeCull;
	float SimpleShadingPixelSize;
	float ReverseProjection;
	float MidLODPixelSize;

	float MeshLODBandPx;
	float HiZEnabled;
	float2 HiZSize;

	float2 ProjectionWLength;
	float HiZMipCount;
	// Separation behind an occluder as a fraction of its view depth.
	float OcclusionDepthBias;
	float CostBiasStartDist;

	float FarLODPixelSize;
	float EdgeFadeFraction;
	// Values below 1 shrink the occlusion sphere for more aggressive culling.
	float OcclusionTightness;
	// Perspective depth is NDCDepthAtInfinity + NDCDepthNumerator / w.
	float NDCDepthAtInfinity;

	float NDCDepthNumerator;
	float2 _pad3;
};

// CullBucketCB fields followed by the dispatch range.
struct CullBucket
{
	uint GroupCount;
	uint SliceTableOffset;
	uint SliceCount;
	uint GroupBase;
	uint TierStride;
	uint OutputOffset;
	uint ArgsOffset;
	float OcclusionRadius;
	float BoundExtent;
	float ModelRadius;
	float DistScale;
	float MinPixelScale;
	float MidLODEnabled;
	float FarLODEnabled;
	float ComplexThreshold;
	float MidLODMeshCost;
	float WavePeriod;
	float TimeBase;
	float PrevTimeBase;
	float FarLODMeshCost;
	float3 CanopyHeights;
	// Lowest alpha threshold among depth-writing draws.
	float AlphaTestRef;
	// Storm wave time now and last frame, wrapped on the CPU (kStormTimerWrap in WindStorm.h).
	float StormTimer;
	float StormPrevTimer;
	// Buckets are sorted by DispatchStart for lookup.
	uint DispatchStart;
	// Set for ground cover its author froze and for plants placed under water.
	uint WindStill;
	// Record capacity per eye. Simple-shading records fill it from the back.
	uint OutputCount;
	uint3 _pad;
};
StructuredBuffer<CullBucket> Buckets : register(t4);

cbuffer DispatchParams : register(b1)
{
	uint BucketCount;
	uint DispatchGroupCount;
	uint DispatchRowWidth;
	uint _dispatchPad;
};

// All threads in a group share one bucket.
groupshared uint SharedActiveGroup;
groupshared CullBucket SharedBucket;
groupshared GrassInstance::CullGroup SharedGroup;
static CullBucket Bucket;

ByteAddressBuffer Instances : register(t0);
StructuredBuffer<GrassInstance::CullGroup> Groups : register(t1);
Texture2D<float> HiZ : register(t2);
// x and y are the run's first source and dispatch group indices.
StructuredBuffer<uint2> SliceTable : register(t3);

static const uint TierCount = 3;
static const uint ArgsStride = 20;
// Each LOD tier has a full-shading and a simple-shading draw group.
static const uint DrawGroupCount = TierCount * 2;
static const uint DrawGroupCulled = DrawGroupCount;

// Each draw group's DrawIndexedInstanced arguments store the instance count at byte offset 4.
RWByteAddressBuffer Args : register(u0);
// Records and skylighting SH per LOD tier.
RWByteAddressBuffer Compacted[TierCount] : register(u1);
RWByteAddressBuffer CompactedLighting[TierCount] : register(u4);

// Reserve output once per eye and occupied draw group to reduce global atomics.
groupshared uint LocalDrawGroupCount[DrawGroupCount * 2];
groupshared uint LocalDrawGroupBase[DrawGroupCount * 2];

float4 ProjectDirection(float3 v, uint eyeIndex)
{
	return float4(dot(CameraViewProj[eyeIndex * 4 + 0].xyz, v), dot(CameraViewProj[eyeIndex * 4 + 1].xyz, v), dot(CameraViewProj[eyeIndex * 4 + 2].xyz, v), dot(CameraViewProj[eyeIndex * 4 + 3].xyz, v));
}

// Invalid clip W must not occlude grass.
float HiZViewDepth(float ndcDepth)
{
	const float w = NDCDepthNumerator / (ndcDepth - NDCDepthAtInfinity);
	return w > 0.0 ? w : 3.402823466e+38;
}

// Eyes share one side-by-side pyramid, so each eye samples only its half.
void HiZEyeRange(int2 dim, uint eyeIndex, out int xMin, out int xMax)
{
	const int eyeHalf = dim.x >> 1;
	xMin = EyeCount > 1 && eyeHalf > 0 ? (int)eyeIndex * eyeHalf : 0;
	xMax = EyeCount > 1 && eyeHalf > 0 ? xMin + eyeHalf - 1 : dim.x - 1;
}

bool OccludedSphere(float3 centerDV, float radius, uint eyeIndex)
{
	const float4 clipOffset = float4(CameraViewProj[eyeIndex * 4 + 0].w, CameraViewProj[eyeIndex * 4 + 1].w, CameraViewProj[eyeIndex * 4 + 2].w, CameraViewProj[eyeIndex * 4 + 3].w);
	const float4 clipC = ProjectDirection(centerDV, eyeIndex) + clipOffset;
	const float minW = clipC.w - radius * ProjectionWLength[eyeIndex];

	// Keep camera-plane intersections visible. [branch] causes fxc X4000 here.
	if (minW <= 1e-4)
		return false;

	const float3 ndc = clipC.xyz / clipC.w;
	// Bound projected extents using the projection gradient and nearest positive W.
	const float gradientX = length(CameraViewProj[eyeIndex * 4 + 0].xyz - ndc.x * CameraViewProj[eyeIndex * 4 + 3].xyz);
	const float gradientY = length(CameraViewProj[eyeIndex * 4 + 1].xyz - ndc.y * CameraViewProj[eyeIndex * 4 + 3].xyz);
	const float gradientZ = length(CameraViewProj[eyeIndex * 4 + 2].xyz - ndc.z * CameraViewProj[eyeIndex * 4 + 3].xyz);

	const float3 extent = (radius / minW) * float3(gradientX, gradientY, gradientZ);
	const float3 ndcLo = ndc - extent - 1e-5;
	const float3 ndcHi = ndc + extent + 1e-5;

	// The near plane is NDC 0 in standard depth and 1 in reverse depth.
	[branch] if (ReverseProjection > 0.5 ? ndcHi.z >= 1.0 : ndcLo.z <= 0.0) return false;

	float2 uvLo = saturate(float2(ndcLo.x, -ndcHi.y) * 0.5 + 0.5);
	float2 uvHi = saturate(float2(ndcHi.x, -ndcLo.y) * 0.5 + 0.5);
	if (EyeCount > 1) {
		uvLo.x = (uvLo.x + (float)eyeIndex) * 0.5;
		uvHi.x = (uvHi.x + (float)eyeIndex) * 0.5;
	}
	const float2 tcLo = uvLo * HiZSize;
	const float2 tcHi = uvHi * HiZSize;

	// This mip covers the footprint with at most 2x2 texels.
	const float wantLevel = ceil(log2(max(max(tcHi.x - tcLo.x, tcHi.y - tcLo.y), 1.0)));

	[branch] if (wantLevel > HiZMipCount - 1.0) return false;

	const float scale = exp2(wantLevel);
	const int level = (int)wantLevel;
	const int2 dimL = max(int2(ceil(HiZSize / scale)), int2(1, 1));
	int xMin, xMax;
	HiZEyeRange(dimL, eyeIndex, xMin, xMax);
	const int2 lo = clamp(int2(floor(tcLo / scale)), int2(xMin, 0), int2(xMax, dimL.y - 1));
	const int2 hi = clamp(int2(floor(tcHi / scale)), int2(xMin, 0), int2(xMax, dimL.y - 1));
	const float tileFarthest = FrameBuffer::FartherDepth(FrameBuffer::FartherDepth(HiZ.Load(int3(lo, level)), HiZ.Load(int3(hi.x, lo.y, level))),
		FrameBuffer::FartherDepth(HiZ.Load(int3(lo.x, hi.y, level)), HiZ.Load(int3(hi, level))));

	// View-space bias stays proportional to occluder depth.
	if (minW > HiZViewDepth(tileFarthest) * (1.0 + OcclusionDepthBias))
		return true;

	// Refining by two mips covers at most 5x5 texels and requires the depth gradient to increase with distance.
	[branch] if (wantLevel < 2.0 || (ReverseProjection > 0.5 ? NDCDepthNumerator <= 0.0 : NDCDepthNumerator >= 0.0)) return false;

	// Compare in NDC to avoid a division for each texel.
	const float ndcLimit = NDCDepthAtInfinity + NDCDepthNumerator * (1.0 + OcclusionDepthBias) / minW;
	const int fineLevel = level - 2;
	const float fineScale = scale * 0.25;

	const int2 dimF = max(int2(ceil(HiZSize / fineScale)), int2(1, 1));
	int fineXMin, fineXMax;
	HiZEyeRange(dimF, eyeIndex, fineXMin, fineXMax);
	const int2 fineLo = clamp(int2(floor(tcLo / fineScale)), int2(fineXMin, 0), int2(fineXMax, dimF.y - 1));
	const int2 fineHi = clamp(int2(floor(tcHi / fineScale)), int2(fineXMin, 0), int2(fineXMax, dimF.y - 1));

	[loop] for (int y = fineLo.y; y <= fineHi.y; ++y)
	{
		[loop] for (int x = fineLo.x; x <= fineHi.x; ++x)
		{
			if (!FrameBuffer::IsNearerDepth(HiZ.Load(int3(x, y, fineLevel)), ndcLimit))
				return false;
		}
	}
	return true;
}

float3 GetCanopyOffset(uint tier, float sizeVariance, float3 up)
{
	const float canopyMid = 0.5 * abs(tier == 0 ? Bucket.CanopyHeights.x : (tier == 1 ? Bucket.CanopyHeights.y : Bucket.CanopyHeights.z));
	return canopyMid * (1.0 + sizeVariance) * up;
}

// Return the draw group or DrawGroupCulled, with the fade and flags of surviving instances.
uint CullInstance(float3 world, float sizeVariance, float3 up, float fadeStart, uint eyeIndex, out float fade, out uint flags)
{
	fade = 0.0;
	flags = 0;

	const float3 dv = world - CameraPos[eyeIndex].xyz;
	const float distSq = dot(dv, dv);
	if (distSq > MaxDistSq)
		return DrawGroupCulled;

	// Frustum bounds include the mesh offset, scaling and deformation.
	const float boundsRadius = Bucket.BoundExtent * max(1.0, abs(1.0 + sizeVariance)) + 128.0;

	[unroll] for (uint p = 0; p < 6; ++p)
	{
		if (dot(FrustumPlanes[eyeIndex * 6 + p].xyz, EyeCount > 1 ? dv : world) - FrustumPlanes[eyeIndex * 6 + p].w < -boundsRadius)
			return DrawGroupCulled;
	}

	const float dist = sqrt(distSq);

	// Conservatively bound the vertex shader's size variation.
	const float instanceRadius = Bucket.ModelRadius * (1.0 + max(sizeVariance, 0.0));

	// Use camera depth so pixel sizing stays consistent across the view.
	const float clipW = dot(CameraViewProj[eyeIndex * 4 + 3].xyz, dv) + CameraViewProj[eyeIndex * 4 + 3].w;
	const float projPx = (instanceRadius * ProjectionWLength[eyeIndex] / max(clipW, 1e-4)) * ProjScale;

	// Seed from world position so compaction cannot change density or LOD choices.
	const uint2 rand = Random::pcg2d(asuint(world.xy) ^ asuint(world.z));

	const float h = Random::BitsToFloat(rand.y);
	const float halfBand = MeshLODBandPx * 0.5;
	const float bandRcp = 1.0 / max(MeshLODBandPx, 1e-4);

	const bool hasMidLOD = Bucket.MidLODEnabled > 0.5;
	const float midWeight = hasMidLOD ? saturate((MidLODPixelSize + halfBand - projPx) * bandRcp) : 0.0;

	// Without a middle mesh, spread the swap from full to far down to half its starting size to hide the larger change.
	const float farStartPx = FarLODPixelSize + halfBand;
	const float farBandRcp = hasMidLOD ? bandRcp : min(bandRcp, 2.0 / max(farStartPx, 1e-4));
	const float farWeight = Bucket.FarLODEnabled > 0.5 ? saturate((farStartPx - projPx) * farBandRcp) : 0.0;

	const uint tier = h < farWeight ? 2 : (h < midWeight ? 1 : 0);

	// Blend mesh cost by swap progress so density does not jump when an instance changes tier.
	const float meshCost = lerp(lerp(Bucket.MinPixelScale, Bucket.MidLODMeshCost, midWeight), Bucket.FarLODMeshCost, farWeight);
	const float distScale = lerp(lerp(Bucket.DistScale, rcp(Bucket.MidLODMeshCost), midWeight), rcp(Bucket.FarLODMeshCost), farWeight);
	const float costRamp = saturate((dist - CostBiasStartDist) / max(CostBiasStartDist, 1e-4));

	const float effCostBias = MeshCostBias * costRamp;
	const float dScale = lerp(1.0, distScale, effCostBias);
	const float effMaxDistSq = MaxDistSq * dScale * dScale;

	if (distSq > effMaxDistSq)
		return DrawGroupCulled;

	const float pxScale = lerp(1.0, meshCost, effCostBias);
	float lodFade = 1.0;
	const float effFullPx = FullDetailPixelSize * pxScale;
	// Reach minimum density at a two-pixel radius before mesh cost bias.
	const float minDensityPx = 2.0 * pxScale;

	if (projPx < effFullPx) {
		const float ratio = saturate((effFullPx - projPx) / max(effFullPx - minDensityPx, 1e-4));
		const float keep = lerp(1.0, LODMinKeep, ratio);
		const float densityRandom = Random::BitsToFloat(rand.x);

		// Scale the fade band with density to avoid retaining too many fading instances.
		const float cutoff = keep * (1.0 + LODFadeBand);
		if (densityRandom > cutoff)
			return DrawGroupCulled;

		lodFade = saturate((cutoff - densityRandom) / max(keep * LODFadeBand, 1e-4));
	}

	const float4 clipOffset = float4(CameraViewProj[eyeIndex * 4 + 0].w, CameraViewProj[eyeIndex * 4 + 1].w, CameraViewProj[eyeIndex * 4 + 2].w, CameraViewProj[eyeIndex * 4 + 3].w);
	const float4 clip = ProjectDirection(dv, eyeIndex) + clipOffset;
	float distFade = 1.0 - saturate((length(FrameBuffer::ToStandardClip(clip, ReverseProjection > 0.5)) - AlphaParam1) / AlphaParam2);
	const float spawnFade = saturate((FadeNow - fadeStart) * FadeInTimeRcp);

	[branch] if (EdgeFadeEnabled != 0 && EdgeFadeFraction > 0.0)
	{
		const float cutoff = AlphaParam2 * abs(dScale);
		const float fadeRange = cutoff * EdgeFadeFraction;
		const float fadeStart = cutoff - fadeRange;
		const float edgeFade = 1.0 - saturate((dist - fadeStart) / max(fadeRange, 1e-4));
		distFade = min(distFade, edgeFade);
	}

	fade = distFade * spawnFade * lodFade;
	if (fade <= InvisibleFadeCull)
		return DrawGroupCulled;

	// Match the vertex shader's packed fade and allow for interpolation rounding.
	const float storedFade = round(saturate(fade) * GrassInstance::RecordFadeMask) / GrassInstance::RecordFadeMask;
	if (storedFade < Bucket.AlphaTestRef - 1e-3)
		return DrawGroupCulled;

	// Occlusion uses the canopy sphere without frustum deformation padding.
	[branch] if (HiZEnabled > 0.5)
	{
		const float3 occCenter = dv + GetCanopyOffset(tier, sizeVariance, up);
		const float occRadius = Bucket.OcclusionRadius * max(1.0, abs(1.0 + sizeVariance));

		if (OccludedSphere(occCenter, occRadius * OcclusionTightness, eyeIndex))
			return DrawGroupCulled;
	}

	flags = tier << GrassInstance::FlagTierShift;
	uint drawGroup = tier;
	if (SimpleShadingPixelSize > 0.0 && projPx < SimpleShadingPixelSize) {
		flags |= GrassInstance::FlagSimpleShading;
		drawGroup += TierCount;
	}

	return drawGroup;
}

/** @brief Lighting at mid canopy, shared by every vertex of the instance in both eyes. */
GrassInstance::InstanceLighting GetInstanceLighting(float3 eyeRel, float3 up, bool simpleShading)
{
	GrassInstance::InstanceLighting lighting;
	lighting.sunAttenuation = GrassInstance::GetSunAttenuation(eyeRel, CameraPos[0].xyz, 0);
	lighting.skylightingSH = 0.0;
	lighting.skylightingShadowVisibility = 1.0;
#if defined(SKYLIGHTING)
	lighting.skylightingSH = GrassInstance::SampleSkylighting(eyeRel, up, lighting.skylightingShadowVisibility, simpleShading);
#endif
	return lighting;
}

// The versioned name must match GetCullCS, so a DLL with a different buffer layout cannot load this shader.
[numthreads(64, 1, 1)] void CullGrassStereoV1(uint3 groupId : SV_GroupID, uint threadIdx : SV_GroupIndex) {
	const uint drawGroupTotal = DrawGroupCount * EyeCount;
	if (threadIdx < drawGroupTotal)
		LocalDrawGroupCount[threadIdx] = 0;

	if (threadIdx == 0) {
		const uint dispatchIdx = groupId.y * DispatchRowWidth + groupId.x;
		bool activeGroup = dispatchIdx < DispatchGroupCount;
		uint bucketIdx = 0;
		uint groupIdx = 0;

		if (activeGroup) {
			uint first = 0;
			uint last = BucketCount - 1;
			[loop] while (first < last)
			{
				const uint mid = (first + last + 1) >> 1;
				if (Buckets[mid].DispatchStart <= dispatchIdx)
					first = mid;
				else
					last = mid - 1;
			}

			bucketIdx = first;
			groupIdx = dispatchIdx - Buckets[first].DispatchStart;
			activeGroup = groupIdx < Buckets[first].GroupCount;
		}

		CullBucket bucket = (CullBucket)0;
		GrassInstance::CullGroup group = (GrassInstance::CullGroup)0;

		if (activeGroup) {
			bucket = Buckets[bucketIdx];

			uint lo = 0;
			uint hi = bucket.SliceCount - 1;
			[loop] while (lo < hi)
			{
				const uint mid = (lo + hi + 1) >> 1;
				if (SliceTable[bucket.SliceTableOffset + mid].y <= groupIdx)
					lo = mid;
				else
					hi = mid - 1;
			}

			const uint2 run = SliceTable[bucket.SliceTableOffset + lo];
			group = Groups[bucket.GroupBase + run.x + (groupIdx - run.y)];
		}

		SharedActiveGroup = activeGroup ? 1u : 0u;
		SharedBucket = bucket;
		SharedGroup = group;
	}
	GroupMemoryBarrierWithGroupSync();

	Bucket = SharedBucket;
	const GrassInstance::CullGroup group = SharedGroup;

	uint drawGroup[2] = { DrawGroupCulled, DrawGroupCulled };
	float fade[2] = { 0.0, 0.0 };
	uint flags[2] = { 0, 0 };
	float3 localPos = 0.0;
	float sizeVariance = 0.0;
	float4 rotation = float4(0.0, 0.0, 0.0, 1.0);

	if (SharedActiveGroup != 0 && threadIdx < group.Count) {
		const uint4 packed = Instances.Load4((group.SourceStart + threadIdx) * GrassInstance::Stride);
		GrassInstance::DecodePosScale(packed, localPos, sizeVariance);
		rotation = GrassInstance::DecodeQuaternion(packed.z, packed.w);
		[unroll] for (uint cullEye = 0; cullEye < 2; ++cullEye)
		{
			if (cullEye < EyeCount)
				drawGroup[cullEye] = CullInstance(localPos + group.Origin, sizeVariance, GrassInstance::GetUpVector(rotation), group.FadeStart, cullEye, fade[cullEye], flags[cullEye]);
		}
	}

	uint localSlot[2] = { 0, 0 };
	[unroll] for (uint countEye = 0; countEye < 2; ++countEye)
	{
		if (countEye < EyeCount && drawGroup[countEye] != DrawGroupCulled)
			InterlockedAdd(LocalDrawGroupCount[countEye * DrawGroupCount + drawGroup[countEye]], 1, localSlot[countEye]);
	}

	GroupMemoryBarrierWithGroupSync();
	if (threadIdx < drawGroupTotal && LocalDrawGroupCount[threadIdx] != 0) {
		uint base;
		Args.InterlockedAdd(Bucket.ArgsOffset + threadIdx * ArgsStride + 4, LocalDrawGroupCount[threadIdx], base);
		LocalDrawGroupBase[threadIdx] = base;
	}
	GroupMemoryBarrierWithGroupSync();
	if (drawGroup[0] == DrawGroupCulled && drawGroup[1] == DrawGroupCulled)
		return;

	const float3 world = localPos + group.Origin;
	float4 currentResponse, previousResponse;
	float2 flutter;
	GrassWindResponse::SampleWithStormTimers(localPos.xy, world.xy, world.xy, Math::IdentityMatrix, Math::IdentityMatrix,
		Bucket.TimeBase * Bucket.WavePeriod, Bucket.PrevTimeBase * Bucket.WavePeriod,
		float2(Bucket.StormTimer, Bucket.StormPrevTimer), true,
		Bucket.WindStill != 0 || WaterHeight::IsBelowSurface(world - FrameBuffer::CameraPosAdjust[0].xyz),
		currentResponse, previousResponse, flutter);
	float4 currentCollision = 0.0;
	float4 previousCollision = 0.0;
#ifdef GRASS_COLLISION
	const float3 currentRoot = world - FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 previousRoot = world - FrameBuffer::CameraPreviousPosAdjust[0].xyz;
	currentCollision = GrassCollision::SampleCurrentDeformation(currentRoot.xy);
	previousCollision = GrassCollision::SamplePreviousDeformation(previousRoot.xy);
	currentCollision.w = smoothstep(GrassCollision::FADE_DISTANCE, 0.0, length(currentRoot));
	previousCollision.w = smoothstep(GrassCollision::FADE_DISTANCE, 0.0, length(previousRoot));
#endif

	// Both eyes share one lighting result, at full quality unless neither draws the instance with full shading.
	const uint lightingDrawGroup = min(drawGroup[0], drawGroup[1]);
	const float3 up = GrassInstance::GetUpVector(rotation);
	const float3 canopyOffset = GetCanopyOffset(lightingDrawGroup % TierCount, sizeVariance, up);
	const uint3 lighting = GrassInstance::PackLighting(GetInstanceLighting(world + canopyOffset - CameraPos[0].xyz, up, lightingDrawGroup >= TierCount));

	const uint4 row1 = uint4(GrassInstance::PackRotation(rotation), GrassInstance::PackRecordHalf2(flutter), lighting.x);
	const uint4 row2 = uint4(GrassInstance::PackRecordHalf4(currentResponse), GrassInstance::PackRecordHalf4(previousResponse));
	const uint4 row3 = uint4(GrassInstance::PackRecordHalf4(currentCollision), GrassInstance::PackRecordHalf4(previousCollision));

	[unroll] for (uint eye = 0; eye < 2; ++eye)
	{
		if (eye >= EyeCount || drawGroup[eye] == DrawGroupCulled)
			continue;
		const uint drawGroupSlot = LocalDrawGroupBase[eye * DrawGroupCount + drawGroup[eye]] + localSlot[eye];
		if (drawGroupSlot >= Bucket.OutputCount)
			continue;

		const uint tier = drawGroup[eye] % TierCount;
		const uint slot = Bucket.OutputOffset + eye * Bucket.TierStride + (drawGroup[eye] < TierCount ? drawGroupSlot : Bucket.OutputCount - 1 - drawGroupSlot);
		const uint recordOffset = slot * GrassInstance::RecordStride;
		const uint4 row0 = uint4(asuint(world), GrassInstance::PackMeta(fade[eye], flags[eye], sizeVariance));

		// Shader Model 5.0 requires literal UAV array indices.
		[unroll] for (uint outTier = 0; outTier < TierCount; ++outTier)
		{
			if (tier == outTier) {
				Compacted[outTier].Store4(recordOffset, row0);
				Compacted[outTier].Store4(recordOffset + 16, row1);
				Compacted[outTier].Store4(recordOffset + 32, row2);
				Compacted[outTier].Store4(recordOffset + 48, row3);
#if defined(SKYLIGHTING)
				CompactedLighting[outTier].Store2(slot * GrassInstance::LightingStride, lighting.yz);
#endif
			}
		}
	}
}
