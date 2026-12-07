
#include "Common/Game.hlsli"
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
		light.positionWS[eyeIndex].xyz -= FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
#endif
		return light;
	}
#if defined(NATIVE_LLF)
#	include "Common/NativeClusterLayout.hlsli"
	Texture2D<uint> nativeClusterWords : register(t36);
	StructuredBuffer<uint4> nativeClusterMetadata : register(t37);

	LightGrid GetLightGrid(uint cluster)
	{
		if (cluster == kNativeUnculledCluster) {
			LightGrid unculled = { kNativeUnculledOffset, SharedData::lightLimitFixSettings.ClusteredLightCount, 0, 0 };
			return unculled;
		}
		const uint offset = NativeClusterOffset(cluster);
		const uint directOffset = nativeClusterMetadata[0].w + cluster * nativeClusterMetadata[1].w;
		LightGrid grid = { directOffset * 2u, nativeClusterWords.Load(int3(NativeClusterTexel(offset), 0)), 0, 0 };
		return grid;
	}

	uint GetLightIndex(uint index)
	{
		if (index & kNativeUnculledOffset)
			return index & ~kNativeUnculledOffset;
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
		if (!all(isfinite(tile)) || any(tile < 0.0) || any(tile >= float3(size)))
			return false;
		const uint3 index = uint3(tile);
		clusterIndex = index.x + size.x * (index.y + size.y * index.z);
		return true;
	}

	bool GetClusterIndex(in float2 uv, in float z, inout uint clusterIndex)
	{
		const float2 clip = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
		const float4 ray = mul(FrameBuffer::CameraProjInverse[0], float4(clip, 0.5, 1.0));
		const float3 world = FrameBuffer::ViewToWorld(ray.xyz * (z / ray.z), true, 0) + FrameBuffer::CameraPosAdjust[0].xyz;
		return GetWorldClusterIndex(world, clusterIndex);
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
		return GetWorldClusterIndex(relativePosition + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, clusterIndex);
#else
		return GetClusterIndex(uv, z, clusterIndex);
#endif
	}

#if !defined(NATIVE_LLF)
#	include "LightLimitFix/ContactShadows.hlsli"
#endif

	bool IsLightIgnored(Light light)
	{
		bool lightIgnored = false;
		if ((light.lightFlags & LightFlags::PortalStrict) && RoomIndex >= 0) {
			lightIgnored = true;
			int roomIndex = RoomIndex;
			[unroll] for (int flagsIndex = 0; flagsIndex < 4; ++flagsIndex)
			{
				if (roomIndex < 32) {
					if (((light.roomFlags[flagsIndex] >> roomIndex) & 1) == 1) {
						lightIgnored = false;
					}
					break;
				}
				roomIndex -= 32;
			}
		}
		return lightIgnored;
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

	// LLF has directional data only for cascades 0/1. The engine mask can be
	// stale or zeroed under LLF, so pixels past cascade 1 must fade to lit.
	float GetDirectionalShadow(float3 worldPosition, float3 worldPositionWS, float2x2 rotationMatrix, uint eyeIndex, out float llfCoverage, out float nativeContactWeight)
	{
		llfCoverage = 0.0;
		nativeContactWeight = 1.0;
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

		// Transform ray to light space for primary cascade
		float3 positionLS = mul(DirectionalShadowLights[0].ShadowProj[primaryCascade], float4(worldPositionWS, 1)).xyz;
		positionLS.z -= DirectionalBias;

		// Sample primary cascade
		float shadow = 0.0;

		[loop] for (int i = 0; i < 8; i++)
		{
			float2 sampleOffset = mul(Random::SpiralSampleOffsets8[i], rotationMatrix);
			float2 sampleUV = positionLS.xy + sampleOffset * PCFRadius2D;
			shadow += dot(float4(DirectionalShadowCascades.GatherRed(LinearSampler, float3(saturate(sampleUV), primaryCascade)) > positionLS.z), 0.25);
		}

		shadow /= 8.0;

		// Blend with secondary cascade if needed
		[branch] if (needsBlending)
		{
			uint secondaryCascade = 1 - primaryCascade;

			positionLS = mul(DirectionalShadowLights[0].ShadowProj[secondaryCascade], float4(worldPositionWS, 1)).xyz;
			positionLS.z -= DirectionalBias;

			float shadowBlend = 0.0;

			[loop] for (int i = 0; i < 8; i++)
			{
				float2 sampleOffset = mul(Random::SpiralSampleOffsets8[i], rotationMatrix);
				float2 sampleUV = positionLS.xy + sampleOffset * PCFRadius2D;
				shadowBlend += dot(float4(DirectionalShadowCascades.GatherRed(LinearSampler, float3(saturate(sampleUV), secondaryCascade)) > positionLS.z), 0.25);
			}

			shadowBlend /= 8.0;

			shadow = lerp(shadow, shadowBlend, cascadeSelect);
		}

		// Focus shadows: high-resolution actor shadows the engine renders to
		// kSHADOWMAPS slices [kFocusShadowBaseSlotIndex .. +FocusShadowCount).
		// Each focus matrix projects worldPositionWS into the actor's clip
		// space; pixels outside [0,1] UV or [0,1] depth aren't covered and
		// contribute no occlusion. Combine via min() so any occluding actor
		// wins. Without this, the player's own shadow vanishes when LLF is
		// on (the cascade has it at lower resolution; focus made it visible).
		//
		// Guards:
		// - SharedData::lightLimitFixSettings.ShadowMapSlots bounds the slice
		//   index so we never sample past the texture's allocated array size
		//   (a real concern with ShadowLightCount < 8 in extended mode).
		// - focusClip.w > EPSILON_DIVISION avoids div-by-zero NaN when the focus
		//   matrix hasn't been populated yet (first frame of a scene load
		//   before the engine's RenderShadowmaps has run the focus loop).
		const uint focusShadowCount = DirectionalShadowLights[0].FocusShadowCount;
		[unroll] for (uint fi = 0; fi < 4; fi++)
		{
			[branch] if (fi >= focusShadowCount) break;
			const uint focusSlice = 4 + fi;  // kFocusShadowBaseSlotIndex
			[branch] if (focusSlice >= SharedData::lightLimitFixSettings.ShadowMapSlots) break;
			float4 focusClip = mul(DirectionalShadowLights[0].FocusShadowProj[fi], float4(worldPositionWS, 1));
			[branch] if (focusClip.w <= EPSILON_DIVISION) continue;
			focusClip.xyz /= focusClip.w;
			float2 focusUV = focusClip.xy * 0.5 + 0.5;
			[branch] if (all(focusUV >= 0.0) && all(focusUV <= 1.0) && focusClip.z >= 0.0 && focusClip.z <= 1.0)
			{
				float focusDepth = focusClip.z - DirectionalBias;
				float focusVis = 0.0;
				[loop] for (int fs = 0; fs < 8; fs++)
				{
					float2 fsOffset = mul(Random::SpiralSampleOffsets8[fs], rotationMatrix);
					float2 fsUV = focusUV + fsOffset * PCFRadius2D;
					focusVis += dot(float4(ShadowMaps.GatherRed(LinearSampler, float3(saturate(fsUV), focusSlice)) > focusDepth), 0.25);
				}
				focusVis /= 8.0;
				shadow = min(shadow, focusVis);
				// Fully occluded -- remaining focus actors can only multiply
				// by zero, so skip their 8-tap GatherRed work on this pixel.
				[branch] if (shadow <= 0.0) break;
			}
		}

		// Within cascade 1's far edge, fade LLF's PCF out before data ends.
		return lerp(shadow, 1.0, fadeFactor);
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

#if !defined(NATIVE_LLF)
#	include "LightLimitFix/LocalRasterShadows.hlsli"
#endif
}
