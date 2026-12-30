
#include "Common/Game.hlsli"
#include "Common/Math.hlsli"
#if defined(PSHADER)
#	include "Common/PBRMath.hlsli"
#endif
#include "Common/DirectLighting.hlsli"
#include "Common/ShadowCoverage.hlsli"
#include "LightLimitFix/Attenuation.hlsli"

namespace LightLimitFix
{

#include "LightLimitFix/Common.hlsli"

	static const float DirectionalBias = 0.5f * (0.00025f) / 3.0f;

	// Shadow Radius for PCF
	static const float PCFRadius2D = 0.002;

	cbuffer StrictLightData : register(b3)
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;  // true world-camera eye for FP shadow projection (w unused)
		Light StrictLights[15];
	};

	StructuredBuffer<Light> lights : register(t35);

	// Native records are persistent absolute-world emitters. Rebase at the
	// consuming camera, not at the asynchronous observation's camera.
	// Strict geometry and baseline clustered records retain their existing ABI.
	Light LoadClusterLight(uint index, uint eyeIndex)
	{
		Light light = lights[index];
#if defined(NATIVE_LLF)
		light.positionWS[eyeIndex].xyz -= SharedData::GetWorldEyePosition(eyeIndex);
#endif
		return light;
	}
#if defined(NATIVE_LLF)
#	include "Common/NativeClusterLayout.hlsli"
	Texture2D<uint> nativeClusterWords : register(t36);
	StructuredBuffer<uint4> nativeClusterMetadata : register(t37);

#	if defined(RAYTRACED_ILLUMINATION)
	static const uint kPatchMask = (1u << NATIVE_PATCH_MASK_BITS) - 1u;
	static const uint kPatchAddress = (1u << NATIVE_PATCH_ADDRESS_BITS) - 1u;
	static const uint kPatchTag = 1u << (NATIVE_PATCH_ADDRESS_BITS + NATIVE_PATCH_MASK_BITS);
	static const uint kOutsidePatchGrid = 0xfffffffeu;

	uint PatchLight(uint4 packed, uint slot)
	{
		return (packed[slot >> 1u] >> ((slot & 1u) * 16u)) & 0xffffu;
	}

	LightGrid PatchedGrid(uint cluster, uint patchInfo)
	{
		const bool outside = cluster == kOutsidePatchGrid;
		const uint offset = NativeClusterOffset(outside ? 0u : cluster);
		const uint count = outside ? 0u : nativeClusterWords.Load(int3(NativeClusterTexel(offset), 0));
		const uint4 packed = nativeClusterMetadata[3];
		uint missing = 0;
		[loop] for (uint slot = 0; slot < (patchInfo & kPatchMask); ++slot) {
			const uint index = PatchLight(packed, slot);
			const uint word = offset + 1u + 2u * (index >> 5u);
			if (outside || !(nativeClusterWords.Load(int3(NativeClusterTexel(word), 0)) & (1u << (index & 31u))))
				missing |= 1u << slot;
		}
		const uint bits = patchInfo >> NATIVE_PATCH_MASK_BITS;
		const uint address = outside ? 0u : (cluster + 1u) << bits;
		LightGrid grid = { kPatchTag | (missing << NATIVE_PATCH_ADDRESS_BITS) | address, count + countbits(missing), 0, 0 };
		return grid;
	}
#	endif

	LightGrid GetLightGrid(uint cluster)
	{
		if (cluster == kNativeUnculledCluster) {
			LightGrid unculled = { kNativeUnculledOffset, SharedData::lightLimitFixSettings.ClusteredLightCount, 0, 0 };
			return unculled;
		}
#	if defined(RAYTRACED_ILLUMINATION)
		const uint patchInfo = nativeClusterMetadata[2].w;
		[branch] if (patchInfo)
			return PatchedGrid(cluster, patchInfo);
#	endif
		const uint offset = NativeClusterOffset(cluster);
		const uint directOffset = nativeClusterMetadata[0].w + cluster * nativeClusterMetadata[1].w;
		LightGrid grid = { directOffset * 2u, nativeClusterWords.Load(int3(NativeClusterTexel(offset), 0)), 0, 0 };
		return grid;
	}

	uint GetLightIndex(uint index)
	{
		if (index & kNativeUnculledOffset)
			return index & ~kNativeUnculledOffset;
#	if defined(RAYTRACED_ILLUMINATION)
		[branch] if (index & kPatchTag) {
			const uint bits = nativeClusterMetadata[2].w >> NATIVE_PATCH_MASK_BITS;
			const uint ordinal = index & ((1u << bits) - 1u);
			uint missing = (index >> NATIVE_PATCH_ADDRESS_BITS) & kPatchMask;
			const uint extra = countbits(missing);
			[branch] if (ordinal < extra) {
				[loop] for (uint slot = 0; slot < ordinal; ++slot)
					missing &= missing - 1u;
				return PatchLight(nativeClusterMetadata[3], uint(firstbitlow(missing)));
			}
			const uint cluster = ((index & kPatchAddress) >> bits) - 1u;
			index = (nativeClusterMetadata[0].w + cluster * nativeClusterMetadata[1].w) * 2u + ordinal - extra;
		}
#	endif
		const uint pair = nativeClusterWords.Load(int3(NativeClusterTexel(index >> 1u), 0));
		return (pair >> ((index & 1u) * 16u)) & 0xffffu;
	}
#else
	StructuredBuffer<uint> lightList : register(t36);
	StructuredBuffer<LightGrid> lightGrid : register(t37);

	LightGrid GetLightGrid(uint cluster) { return lightGrid[cluster]; }
	uint GetLightIndex(uint index) { return lightList[index]; }
#endif

#if defined(NATIVE_LLF)
	bool GetWorldClusterIndex(float3 world, inout uint clusterIndex)
	{
		if (!SharedData::lightLimitFixSettings.ClusteredLightCount)
			return false;
		// Exact full inventory on cold start or a changed light envelope. This
		// never samples unfinished storage or loses lights waiting for DX12.
		if (!SharedData::lightLimitFixSettings.ClusterSize.x) {
			clusterIndex = kNativeUnculledCluster;
			return true;
		}
		const float3 origin = asfloat(nativeClusterMetadata[0].xyz);
		const float3 inverseCell = asfloat(nativeClusterMetadata[1].xyz);
		const uint3 size = nativeClusterMetadata[2].xyz;
		const float3 tile = floor((world - origin) * inverseCell);
		if (!all(isfinite(tile)) || any(tile < 0.0) || any(tile >= float3(size))) {
#	if defined(RAYTRACED_ILLUMINATION)
			if (nativeClusterMetadata[2].w && all(isfinite(tile))) {
				clusterIndex = kOutsidePatchGrid;
				return true;
			}
#	endif
			return false;
		}
		const uint3 index = uint3(tile);
		clusterIndex = index.x + size.x * (index.y + size.y * index.z);
		return true;
	}
#else
	bool GetClusterIndex(in float2 uv, in float z, inout uint clusterIndex)
	{
		bool found = false;
		[branch] if (SharedData::lightLimitFixSettings.ClusteredLightCount > 0)
		{
			const uint3 clusterSize = SharedData::lightLimitFixSettings.ClusterSize.xyz;

			if (!FrameBuffer::FrameParams.y)  // Fix first person lights
				uv = 0.5;

			z = max(z, SharedData::CameraData.y);

			uint clusterZ = log(z / SharedData::CameraData.y) * clusterSize.z / log(SharedData::CameraData.x / SharedData::CameraData.y);
			uint3 cluster = uint3(uint2(uv * clusterSize.xy), clusterZ);

			// Bounds validation to prevent out-of-range cluster indices
			if (all(cluster < clusterSize)) {
				clusterIndex = cluster.x + (clusterSize.x * cluster.y) + (clusterSize.x * clusterSize.y * cluster.z);
				found = true;
			}
		}
		return found;
	}
#endif

	// Native callers already have the actual receiver position. Baseline
	// permutations retain their original screen/depth cluster lookup.
	bool GetClusterIndex(float2 uv, float z, float3 relativePosition, uint eyeIndex, inout uint clusterIndex)
	{
#if defined(NATIVE_LLF)
		return GetWorldClusterIndex(relativePosition + SharedData::GetWorldEyePosition(eyeIndex), clusterIndex);
#else
		return GetClusterIndex(uv, z, clusterIndex);
#endif
	}

	// Grass, particles and fog have no geometry room binding, so a previous draw's room cannot establish membership.
	bool IsLightIgnoredWithoutRoom(Light light)
	{
#if defined(NATIVE_LLF)
		// Traced rays already stop a lamp at walls, so rooms must not remove light the traced ratio counted.
		return (light.lightFlags & LightFlags::PortalStrict) != 0u && !DirectLighting::IsActive();
#else
		return false;
#endif
	}

	static const uint ROOM_FLAG_COUNT = 128;  // Bits in Light::roomFlags

	bool IsLightIgnored(Light light)
	{
#if defined(NATIVE_LLF)
		if (RoomIndex < 0 || DirectLighting::IsActive())
			return IsLightIgnoredWithoutRoom(light);
#endif
		// The unsigned compare also rejects -1, which means no room
		if (!(light.lightFlags & LightFlags::PortalStrict) || (uint)RoomIndex >= ROOM_FLAG_COUNT)
			return false;

		// Index the word directly: NVIDIA drivers miscompile an unrolled loop here in unoptimized shaders
		return !(light.roomFlags[(uint)RoomIndex >> 5] & (1u << (RoomIndex & 31)));
	}

	struct ShadowLightData
	{
		column_major float4x4 ShadowProj;
		column_major float4x4 InvShadowProj;
		float4 ShadowLightParam;
		// Atlas tile UV transform: xy = scale, zw = offset; x == 0 means no
		// atlas tile (sample the kSHADOWMAPS array slice instead).
		float4 AtlasRect;
		// x = shadow fade-in blend [0,1] (0 = just gained a shadow, blend
		// fully toward lit; 1 = fade complete, sample normally). yzw reserved.
		float4 FadeParam;
	};

	// t100/t101 are reserved for Grass Collision (its Collision texture binds at
	// t100, and shaders like RunGrass include both features). LLF shadow data
	// uses t102/t103 to avoid the collision; keep the C++ PSSetShaderResources
	// slots in src/Features/LightLimitFix/ShadowRenderer.cpp in sync.
	StructuredBuffer<ShadowLightData> Shadows : register(t102);
	Texture2DArray<float> ShadowMaps : register(t103);
	Texture2D<float> ShadowAtlasTex : register(t104);
	Texture2DArray<float> DirectionalShadowCascades : register(t99);

#include "LightLimitFix/LocalRasterShadows.hlsli"

	static const float TexelPCFRadius = 2.0;
	static const float TexelNormalOffset = 1.5;
	static const float TexelDepthBias = 0.25;

	float SampleDirectionalCascade(uint cascade, float3 positionWS, float3 surfaceNormal, float2x2 rotationMatrix)
	{
		const float4x4 shadowProj = DirectionalShadowLights[0].ShadowProj[cascade];
		float radius = PCFRadius2D;
		float bias = DirectionalBias;
		float width, height, slices;
		DirectionalShadowCascades.GetDimensions(width, height, slices);
		if (SharedData::lightLimitFixSettings.TexelSizedSunShadows) {
			const float texelWorld = 1.0 / max(length(shadowProj[0].xyz) * width, EPSILON_DIVISION);
			const float3 towardSun = -normalize(shadowProj[2].xyz);
			const float facing = dot(surfaceNormal, towardSun);
			const float sinSun = sqrt(saturate(1.0 - facing * facing));
			positionWS += (facing < 0.0 ? -surfaceNormal : surfaceNormal) * (texelWorld * TexelNormalOffset * sinSun);
			radius = TexelPCFRadius / width;
			bias = texelWorld * TexelDepthBias * length(shadowProj[2].xyz);
		}

		float3 positionLS = mul(shadowProj, float4(positionWS, 1)).xyz;
		positionLS.z -= bias;

		float shadow = 0.0;
		[loop] for (int i = 0; i < 8; i++)
		{
			float2 sampleOffset = mul(Random::SpiralSampleOffsets8[i], rotationMatrix);
			float2 sampleUV = positionLS.xy + sampleOffset * radius;
			if (SharedData::lightLimitFixSettings.SmoothSunShadowEdges) {
				float2 weight;
				float2 gatherUV = BilinearGatherUV(saturate(sampleUV), float2(width, height), weight);
				shadow += BilinearCompare(DirectionalShadowCascades.GatherRed(LinearSampler, float3(gatherUV, cascade)), positionLS.z, weight);
			} else {
				shadow += dot(float4(DirectionalShadowCascades.GatherRed(LinearSampler, float3(saturate(sampleUV), cascade)) > positionLS.z), 0.25);
			}
		}
		return shadow / 8.0;
	}

	// Geometric normal for the texel-sized normal offset. Uses derivatives, so call it from uniform control flow.
	float3 GetSunShadowNormal(float3 worldPosition)
	{
		float3 normal = 0.0;
#if defined(PSHADER)
		if (SharedData::lightLimitFixSettings.TexelSizedSunShadows)
			normal = PBR::GetThinSurfaceFaceNormal(worldPosition, -worldPosition, 0.0);
#endif
		return normal;
	}

	// LLF has directional data only for cascades 0/1. The engine mask can be
	// stale or zeroed under LLF, so pixels past cascade 1 must fade to lit.
	float GetDirectionalShadowWithNormal(float3 worldPosition, float3 worldPositionWS, float3 surfaceNormal, float2x2 rotationMatrix, uint eyeIndex, out float llfCoverage, out float nativeContactWeight)
	{
		llfCoverage = 0.0;
		nativeContactWeight = 1.0;
		[branch] if (DirectLighting::IsActive())
		{
			llfCoverage = 1.0;
			return DirectLighting::SampleVolume(worldPositionWS + surfaceNormal * DirectLighting::SurfaceOffset(worldPositionWS)).a;
		}
		const float2 endSplitDistances = DirectionalShadowLights[0].EndSplitDistances;

		float shadowMapDepth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(worldPosition, eyeIndex));
		// Blend from LLF PCF deep in cascade 1 toward lit as we approach
		// cascade 1's far edge, avoiding a hard discontinuity.
		//
		// Previous formula used `dot(worldPosition, worldPosition) /
		// EndSplitDistances.y` -- dimensionally wrong (length^2 / length)
		// AND inverted (close pixels got engineMaskShadow, far got LLF).
		// Because `worldPosition` is camera-relative in Skyrim's vertex
		// output, that produced a visible ~sqrt(EndSplitDistances.y)-radius
		// ring around the camera that moved with the player -- a clear
		// HMD-tracked artifact in VR. Switching to linear `shadowMapDepth`
		// and reversing the blend direction makes the handoff a smooth
		// world-anchored transition at the cascade boundary.
		float fadeFactor = smoothstep(endSplitDistances.y * ShadowCoverage::NativeFadeStartFraction,
			endSplitDistances.y, shadowMapDepth);
		if (ShadowSampling::HasDistantShadows())
			nativeContactWeight = 1.0 - fadeFactor;

		// Past cascade 1 there is no LLF cascade data.
		if (shadowMapDepth > endSplitDistances.y) {
			return 1.0;
		}

		llfCoverage = 1.0 - fadeFactor;

		// Compute cascade blend factor
		float cascadeSelect = smoothstep(DirectionalShadowLights[0].StartSplitDistances.y, endSplitDistances.x, shadowMapDepth);

		// Determine which cascade(s) to sample
		uint primaryCascade = cascadeSelect;
		bool needsBlending = (cascadeSelect > 0.0) && (cascadeSelect < 1.0);

		float shadow = SampleDirectionalCascade(primaryCascade, worldPositionWS, surfaceNormal, rotationMatrix);

		// Blend with secondary cascade if needed
		[branch] if (needsBlending)
		{
			float shadowBlend = SampleDirectionalCascade(1 - primaryCascade, worldPositionWS, surfaceNormal, rotationMatrix);
			shadow = lerp(shadow, shadowBlend, cascadeSelect);
		}

		// Within cascade 1's far edge, fade LLF's PCF out before data ends.
		return lerp(shadow, 1.0, fadeFactor);
	}

	float GetDirectionalShadow(float3 worldPosition, float3 worldPositionWS, float2x2 rotationMatrix, uint eyeIndex, out float llfCoverage, out float nativeContactWeight)
	{
		return GetDirectionalShadowWithNormal(worldPosition, worldPositionWS, GetSunShadowNormal(worldPosition), rotationMatrix, eyeIndex, llfCoverage, nativeContactWeight);
	}

	float GetDirectionalShadow(float3 worldPosition, float3 worldPositionWS, float2x2 rotationMatrix, uint eyeIndex, out float llfCoverage)
	{
		float nativeContactWeight;
		return GetDirectionalShadow(worldPosition, worldPositionWS, rotationMatrix, eyeIndex, llfCoverage, nativeContactWeight);
	}

	// Convenience overload: callers without TexShadowMaskSampler bound
	// (e.g. Particle.hlsl) get the lit-fallback behaviour (1.0) past
	// cascade 1, matching the pre-engine-mask behaviour for those paths.
	float GetDirectionalShadow(float3 worldPosition, float3 worldPositionWS, float2x2 rotationMatrix, uint eyeIndex = 0)
	{
		float llfCoverage;
		float nativeContactWeight;
		return GetDirectionalShadow(worldPosition, worldPositionWS, rotationMatrix, eyeIndex, llfCoverage, nativeContactWeight);
	}
}
