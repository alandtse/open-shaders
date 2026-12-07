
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

	// Per-eye stereo-stable IGN coord. In VR we use screenUV (per-eye via
	// CameraProj[eye]) instead of SV_Position so both eyes hash the same
	// value at the same world pixel — SV_Position differs between eyes in
	// a packed stereo buffer, producing per-eye jitter that reads as flicker
	// on contact-shadow recipients.
	//
	// BufferDim.x is the full packed stereo width (kMAIN spans both eyes
	// side-by-side), so the 0.5 factor lands us on the per-eye integer
	// pixel grid — same IGN frequency as flat mode for a buffer sized
	// (BufferDim.x/2, BufferDim.y). Do not drop the 0.5: that over-samples
	// IGN by ~2x in X, giving a higher-frequency noise pattern, not lower.
	float2 GetContactShadowNoiseCoord(float2 screenPosition, float2 screenUV)
	{
#if defined(VR)
		return screenUV * float2(SharedData::BufferDim.x * 0.5, SharedData::BufferDim.y);
#else
		return screenPosition;
#endif
	}

	// Skyrim's first-person viewmodel renders in a compressed depth range below this
	// linearized value; reject occluders there since the viewmodel isn't in the world.
	static const float CONTACT_SHADOW_FIRST_PERSON_MAX_DEPTH = 16.5;

	static const float CONTACT_SHADOW_REFERENCE_DEPTH = 100.0;

	static const uint CONTACT_SHADOW_COARSE_STEPS = 4;

	static const float CONTACT_SHADOW_MIN_PIXELS_PER_STEP = 1.0;

	static const float CONTACT_SHADOW_MIN_RAY_DEPTH = 1.0;

	static const float CONTACT_SHADOW_MARCH_EXPONENT = 2.0;

	static const float CONTACT_SHADOW_RAY_END_FADE = 4.0;

	static const float CONTACT_SHADOW_DEPTH_BIAS = 2.0 / 65536.0;

	static const float CONTACT_SHADOW_DISTANCE_FADE = 4.0;

	static const float CONTACT_SHADOW_INTENSITY_FADE = 10.0;

	/// Contact shadow strength at a view depth: full until the last quarter of Max Distance, then
	/// fading to none at it, so the shadow never switches off at one depth.
	float GetContactShadowDistanceFade(float viewDepth)
	{
		return saturate((1.0 - viewDepth / SharedData::lightLimitFixSettings.ContactShadowMaxDistance) * CONTACT_SHADOW_DISTANCE_FADE);
	}

	/// Contact shadow strength of a clustered light by its normalized falloff, easing in above Min
	/// Light Intensity, so a flickering radius never switches the shadow on and off.
	float GetContactShadowIntensityFade(float lightDistance, float invRadius)
	{
		const float falloff = saturate(lightDistance * invRadius);
		return saturate((1.0 - falloff * falloff - SharedData::lightLimitFixSettings.ContactShadowMinIntensity) * CONTACT_SHADOW_INTENSITY_FADE);
	}

	// Depth buffer raymarching for contact shadows, after Tomasz Stachowiak's (h3r2tic) gist
	// https://gist.github.com/h3r2tic/9c8356bdaefbe80b1a22ae0aaee192db (Apache-2.0 / MIT).
	struct ContactShadowRay
	{
		float2 uvOrigin;
		float2 uvDelta;
		float2 inverseDepth;
		float tMax;
	};

	// Ray bounds in per-eye mono UV, where [0,1] spans this eye's half of a packed stereo buffer.
	ContactShadowRay GetContactShadowRay(float3 viewPosition, float3 endPosition, uint a_eyeIndex)
	{
		ContactShadowRay ray;
		ray.uvOrigin = FrameBuffer::ViewToUV(viewPosition, true, a_eyeIndex);
		ray.uvDelta = FrameBuffer::ViewToUV(endPosition, true, a_eyeIndex) - ray.uvOrigin;
		ray.inverseDepth.x = rcp(viewPosition.z);
		ray.inverseDepth.y = rcp(endPosition.z) - ray.inverseDepth.x;

		const float2 room = saturate(ray.uvDelta >= 0.0 ? 1.0 - ray.uvOrigin : ray.uvOrigin);
		const float2 axisT = room / max(abs(ray.uvDelta), 1e-7);
		ray.tMax = min(1.0, min(axisT.x, axisT.y));
		return ray;
	}

	float GetContactShadowRayT(ContactShadowRay ray, float u)
	{
		return ray.tMax * pow(u, CONTACT_SHADOW_MARCH_EXPONENT);
	}

	float GetContactShadowRayDepth(ContactShadowRay ray, float t)
	{
		return rcp(ray.inverseDepth.x + ray.inverseDepth.y * t);
	}

	uint GetContactShadowPixelLimitedSteps(ContactShadowRay ray, uint requestedSteps)
	{
		// BufferDim.x spans both eyes in VR, so a per-eye UV delta covers only half that width:
		// without the 0.5 every step covers twice the intended screen distance.
#if defined(VR)
		const float2 pixelScale = float2(FrameBuffer::DynamicResolutionParams1.x * SharedData::BufferDim.x * 0.5,
			FrameBuffer::DynamicResolutionParams1.y * SharedData::BufferDim.y);
#else
		const float2 pixelScale = FrameBuffer::DynamicResolutionParams1.xy * SharedData::BufferDim.xy;
#endif
		const float rayPixels = length(ray.uvDelta * ray.tMax * pixelScale);
		return min(requestedSteps, (uint)max(2.0, floor(rayPixels / CONTACT_SHADOW_MIN_PIXELS_PER_STEP)));
	}

	float2 GetContactShadowSceneDepths(float2 uv, uint a_eyeIndex)
	{
		const float2 coord = SharedData::ConvertUVToSampleUV(uv, a_eyeIndex);

		const float2 texel = coord * SharedData::BufferDim.xy - 0.5;
		const float2 maxBase = floor(FrameBuffer::DynamicResolutionParams1.xy * SharedData::BufferDim.xy) - 2.0;
#if defined(VR)
		// Keep the 2x2 block inside this eye's half: a straddling block reads the other eye's
		// depth (phantom occluder at the seam). Widths are dynamic-resolution scaled.
		const float eyeWidth = FrameBuffer::DynamicResolutionParams1.x * SharedData::BufferDim.x * 0.5;
		const float minBaseX = a_eyeIndex ? ceil(eyeWidth) : 0.0;
		const float maxBaseX = floor(a_eyeIndex ? 2.0 * eyeWidth : eyeWidth) - 2.0;
#else
		const float minBaseX = 0.0;
		const float maxBaseX = maxBase.x;
#endif
		const float2 base = clamp(floor(texel), float2(minBaseX, 0.0), float2(maxBaseX, maxBase.y));
		const float2 weight = saturate(texel - base);

		const float4 depths = SharedData::DepthTexture.GatherRed(LinearSampler, (base + 1.0) * SharedData::BufferDim.zw);
		const float filtered = lerp(lerp(depths.w, depths.z, weight.x), lerp(depths.x, depths.y, weight.x), weight.y);
		const float nearest = weight.x < 0.5 ? (weight.y < 0.5 ? depths.w : depths.x) : (weight.y < 0.5 ? depths.z : depths.y);

		const float2 linearDepths = SharedData::GetScreenDepths(float4(filtered, nearest, 0, 0)).xy;
		return float2(max(linearDepths.x, linearDepths.y), min(linearDepths.x, linearDepths.y));
	}

	bool MayBeOccluded(ContactShadowRay ray, float thickness, uint a_eyeIndex)
	{
		float previousRayDepth = rcp(ray.inverseDepth.x);
		float previousDelta = 0.0;
		bool havePrevious = false;

		[unroll] for (uint i = 0; i < CONTACT_SHADOW_COARSE_STEPS; i++)
		{
			const float t = GetContactShadowRayT(ray, float(i + 1) / float(CONTACT_SHADOW_COARSE_STEPS));
			const float rayDepth = GetContactShadowRayDepth(ray, t);
			const float slack = abs(rayDepth - previousRayDepth);
			previousRayDepth = rayDepth;

			const float sceneDepth = SharedData::GetScreenDepth(ray.uvOrigin + ray.uvDelta * t, a_eyeIndex);
			if (sceneDepth <= CONTACT_SHADOW_FIRST_PERSON_MAX_DEPTH)
				return true;

			const float delta = rayDepth - sceneDepth;
			if (delta > -slack && delta < thickness + slack)
				return true;

			if (havePrevious && min(previousDelta, delta) < thickness && max(previousDelta, delta) > 0.0)
				return true;
			previousDelta = delta;
			havePrevious = true;
		}
		return false;
	}

	float ContactShadows(float3 viewPosition, float noise2D, float3 lightDirectionVS, float lightDistance, uint contactShadowSteps, uint a_eyeIndex = 0)
	{
		if (contactShadowSteps == 0)
			return 1.0;

		const float perspectiveScale = max(viewPosition.z, CONTACT_SHADOW_REFERENCE_DEPTH) / CONTACT_SHADOW_REFERENCE_DEPTH;
		const float thickness = SharedData::lightLimitFixSettings.ContactShadowDepthThickness * perspectiveScale;
		const float depthBias = CONTACT_SHADOW_DEPTH_BIAS * SharedData::CameraData.z / SharedData::CameraData.w;

		float rayLength = min(SharedData::lightLimitFixSettings.ContactShadowLength * perspectiveScale, lightDistance);
		rayLength = min(rayLength, (viewPosition.z - CONTACT_SHADOW_MIN_RAY_DEPTH) / max(-lightDirectionVS.z, 1e-6));

		const ContactShadowRay ray = GetContactShadowRay(viewPosition, viewPosition + lightDirectionVS * max(rayLength, 0.0), a_eyeIndex);
		const uint marchSteps = GetContactShadowPixelLimitedSteps(ray, contactShadowSteps);

		bool march = true;
		[branch] if (marchSteps > CONTACT_SHADOW_COARSE_STEPS)
			march = MayBeOccluded(ray, thickness, a_eyeIndex);

		float occlusion = 0.0;
		[branch] if (march)
		{
			const float jitter = 1.0 - noise2D;
			const float stepScale = rcp(float(marchSteps));
			[loop] for (uint i = 0; i < marchSteps; i++)
			{
				const float t = GetContactShadowRayT(ray, (float(i) + jitter) * stepScale);
				const float rayDepth = GetContactShadowRayDepth(ray, t);

				const float2 sceneDepths = GetContactShadowSceneDepths(ray.uvOrigin + ray.uvDelta * t, a_eyeIndex);

				const bool behindSurface = rayDepth > sceneDepths.x * (1.0 + sceneDepths.x * depthBias);

				const bool withinThickness = rayDepth - sceneDepths.y < thickness;

				if (sceneDepths.y > CONTACT_SHADOW_FIRST_PERSON_MAX_DEPTH && behindSurface && withinThickness) {
					occlusion = saturate((1.0 - t) * CONTACT_SHADOW_RAY_END_FADE);
					break;
				}
			}
		}

		return 1.0 - occlusion;
	}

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

	float SampleShadowGather(uint shadowIndex, float2 uv, float receiverDepth)
	{
		float4 samples = ShadowMaps.GatherRed(LinearSampler, float3(uv, shadowIndex));
		return dot(float4(samples > receiverDepth), 0.25);
	}

	// Atlas tap: uv already transformed and clamped into the tile.
	float SampleShadowGatherAtlas(float2 uv, float receiverDepth)
	{
		float4 samples = ShadowAtlasTex.GatherRed(LinearSampler, uv);
		return dot(float4(samples > receiverDepth), 0.25);
	}

	// Gather's 2x2 footprint half-extent plus filter margin, in texels; sets
	// how far inside the tile edge taps are clamped.
	static const float TileGuardTexels = 1.5;

	// Precomputes the atlas-space clamp band (tile inset by the guard) once
	// per light; loop-invariant like GetTileClamp.
	void GetAtlasClamp(float4 atlasRect, out float2 clampLo, out float2 clampHi)
	{
		float width, height;
		ShadowAtlasTex.GetDimensions(width, height);
		float2 guard = TileGuardTexels / float2(width, height);
		clampLo = atlasRect.zw + guard;
		clampHi = atlasRect.zw + atlasRect.xy - guard;
	}

	// Full-slice UV -> clamped atlas UV for a tile.
	float2 AtlasUV(float2 uv, float4 atlasRect, float2 clampLo, float2 clampHi)
	{
		return clamp(atlasRect.zw + uv * atlasRect.xy, clampLo, clampHi);
	}

	// Rasterized tile scale for a slot (VariableResolutionTiles): the content
	// occupies the corner-anchored [0, scale]^2 sub-rect of its slice. <= 0 or
	// > 1 means full slice -- the sentinel keeps zero-filled slots and
	// mixed-build DLLs on vanilla sampling.
	float GetTileScale(ShadowLightData shadowLightData)
	{
		float scale = shadowLightData.ShadowLightParam.w;
		return (scale <= 0.0 || scale > 1.0) ? 1.0 : scale;
	}

	// Precomputes the tile clamp band once per light. GetDimensions and the
	// divide are loop-invariant; hoisting them out of the unrolled PCF taps
	// must not depend on the optimizer.
	void GetTileClamp(float tileScale, out float clampLo, out float clampHi)
	{
		clampLo = 0.0;
		clampHi = 1.0;
		if (tileScale < 1.0) {
			float width, height, slices;
			ShadowMaps.GetDimensions(width, height, slices);
			clampLo = TileGuardTexels / width;
			clampHi = tileScale - clampLo;
		}
	}

	// Map a full-slice UV into the tile, clamping the tap a guard band inside
	// the tile so Gather never reads the unrasterized rest of the slice
	// (far-plane clear reads as fully lit). Full-slice slots pass through
	// untouched to keep vanilla edge behavior.
	float2 TileUV(float2 uv, float tileScale, float clampLo, float clampHi)
	{
		return (tileScale < 1.0) ? clamp(uv * tileScale, clampLo, clampHi) : uv;
	}

	// Loop-invariant clamp band for the PCF taps of one light, for either
	// storage (atlas tile or corner-anchored array sub-rect).
	void GetShadowTapClamp(bool useAtlas, float4 atlasRect, float tileScale, out float2 clampLo, out float2 clampHi)
	{
		if (useAtlas) {
			GetAtlasClamp(atlasRect, clampLo, clampHi);
		} else {
			float lo, hi;
			GetTileClamp(tileScale, lo, hi);
			clampLo = lo;
			clampHi = hi;
		}
	}

	// One PCF tap through either storage; uv is full-slice space.
	float SampleShadowTap(uint shadowIndex, float2 uv, float depth, bool useAtlas, float4 atlasRect, float tileScale, float2 clampLo, float2 clampHi)
	{
		float shadow;
		[branch] if (useAtlas)
			shadow = SampleShadowGatherAtlas(AtlasUV(uv, atlasRect, clampLo, clampHi), depth);
		else shadow = SampleShadowGather(shadowIndex, TileUV(uv, tileScale, clampLo.x, clampHi.x), depth);
		return shadow;
	}

	// The four stored depths around a tap through either storage; uv is full-slice space.
	float4 GatherShadowDepths(uint shadowIndex, float2 uv, bool useAtlas, float4 atlasRect, float tileScale, float2 clampLo, float2 clampHi)
	{
		float4 depths;
		[branch] if (useAtlas)
			depths = ShadowAtlasTex.GatherRed(LinearSampler, AtlasUV(uv, atlasRect, clampLo, clampHi));
		else depths = ShadowMaps.GatherRed(LinearSampler, float3(TileUV(uv, tileScale, clampLo.x, clampHi.x), shadowIndex));
		return depths;
	}

	// Bilinear-weighted compare (one Gather, fractional-texel lerp) so a lone tap
	// has smooth edges instead of the four-step box of SampleShadowGather.
	float BilinearCompare(float4 samples, float receiverDepth, float2 weight)
	{
		float4 lit = float4(samples > receiverDepth);
		return lerp(lerp(lit.w, lit.z, weight.x), lerp(lit.x, lit.y, weight.x), weight.y);
	}

	// Single smooth tap through either storage; uv is full-slice space.
	float SampleShadowTapBilinear(uint shadowIndex, float2 uv, float depth, bool useAtlas, float4 atlasRect, float tileScale, float2 clampLo, float2 clampHi)
	{
		float width, height, slices;
		float2 tapUV;
		float4 samples;
		float2 texelPosition;
		[branch] if (useAtlas)
		{
			ShadowAtlasTex.GetDimensions(width, height);
			tapUV = AtlasUV(uv, atlasRect, clampLo, clampHi);
			texelPosition = tapUV * float2(width, height) - 0.5;
			samples = ShadowAtlasTex.GatherRed(LinearSampler, (floor(texelPosition) + 1.0) / float2(width, height));
		}
		else
		{
			ShadowMaps.GetDimensions(width, height, slices);
			tapUV = TileUV(uv, tileScale, clampLo.x, clampHi.x);
			texelPosition = tapUV * float2(width, height) - 0.5;
			samples = ShadowMaps.GatherRed(LinearSampler, float3((floor(texelPosition) + 1.0) / float2(width, height), shadowIndex));
		}
		return BilinearCompare(samples, depth, frac(texelPosition));
	}

	// sampleCount: 1 = one bilinear tap at the center, anything else = the 8-tap rotated kernel.
	float GetSpotlightShadow(ShadowLightData shadowLightData, uint shadowIndex, float4 positionLS, float2x2 rotationMatrix, uint sampleCount)
	{
		const float tileScale = GetTileScale(shadowLightData);
		positionLS.xyz /= positionLS.w;
		positionLS.xy = positionLS.xy * 0.5 + 0.5;
		// Texel world size grows by 1/scale on reduced tiles; scale the
		// depth bias with it or small classes show acne.
		positionLS.z -= shadowLightData.ShadowLightParam.z / tileScale;

		const bool useAtlas = shadowLightData.AtlasRect.x > 0.0;
		float2 clampLo, clampHi;
		GetShadowTapClamp(useAtlas, shadowLightData.AtlasRect, tileScale, clampLo, clampHi);
		[branch] if (sampleCount <= 1) return SampleShadowTapBilinear(shadowIndex, positionLS.xy, positionLS.z, useAtlas, shadowLightData.AtlasRect, tileScale, clampLo, clampHi);
		float shadow = 0.0;

		// Dynamic loop instead of unrolling this branchy tap body 8x: measured
		// ~3x faster GPU cost AND ~29% faster fxc /O3 compile time versus the
		// unrolled version (Tracy zone comparison, 26k+ samples each side).
		[loop] for (int i = 0; i < 8; i++)
		{
			float2 sampleOffset = mul(Random::SpiralSampleOffsets8[i], rotationMatrix);
			float2 uv = positionLS.xy + sampleOffset * PCFRadius2D;
			shadow += SampleShadowTap(shadowIndex, uv, positionLS.z, useAtlas, shadowLightData.AtlasRect, tileScale, clampLo, clampHi);
		}

		return shadow / 8.0;
	}

	/// Radius, in paraboloid units, of the rim a PCF tap is held inside: the tile guard, in texels of the
	/// tile's coarser axis, short of the edge the paraboloid pass rasterizes to.
	float GetParaboloidRimRadius(bool useAtlas, float4 atlasRect, float tileScale, bool isDualParaboloid)
	{
		float width, height, slices;
		[branch] if (useAtlas)
		{
			ShadowAtlasTex.GetDimensions(width, height);
			height *= atlasRect.y;
		}
		else
		{
			ShadowMaps.GetDimensions(width, height, slices);
			height *= tileScale;
		}
		return 1.0 - (isDualParaboloid ? 4.0 : 2.0) * TileGuardTexels / max(height, 1.0);
	}

	/// Pulls a tap back inside its own paraboloid: past the rim the map holds no depth and reads
	/// as lit, which lightens every shadow along the seam between the two halves.
	float2 ClampToParaboloid(float2 uv, bool lowerHalf, bool isDualParaboloid, float rimRadius)
	{
		float2 q;
		q.x = 2.0 * uv.x - 1.0;
		q.y = isDualParaboloid ? (lowerHalf ? 3.0 - 4.0 * uv.y : 4.0 * uv.y - 1.0) : 2.0 * uv.y - 1.0;
		const float q2 = dot(q, q);
		float2 clamped = uv;
		[branch] if (q2 > rimRadius * rimRadius)
		{
			q *= rimRadius * rsqrt(q2);
			clamped = float2(q.x * 0.5 + 0.5, isDualParaboloid ? (lowerHalf ? 3.0 - q.y : q.y + 1.0) * 0.25 : q.y * 0.5 + 0.5);
		}
		return clamped;
	}

	float SampleParaboloidShadowTaps(uint shadowIndex, float2 sampleUV, float depth, float2x2 rotationMatrix, bool isDualParaboloid, float tileScale, float4 atlasRect, float pcfRadius, float2 clampLo, float2 clampHi, bool lowerHalf, float rimRadius, bool useAtlas)
	{
		float shadow = 0.0;

		// See GetSpotlightShadow: dynamic loop instead of unrolling the
		// branchy tap body 8x.
		[loop] for (int i = 0; i < 8; i++)
		{
			float2 offset = mul(Random::SpiralSampleOffsets8[i], rotationMatrix) * pcfRadius;
			float2 uv = ClampToParaboloid(sampleUV + offset, lowerHalf, isDualParaboloid, rimRadius);

			shadow += SampleShadowTap(shadowIndex, uv, depth, useAtlas, atlasRect, tileScale, clampLo, clampHi);
		}

		return shadow;
	}

	// PCF sample around a paraboloid UV.
	//   isDualParaboloid = true  : the slice contains two stacked paraboloids
	//                              (omni: upper in y∈[0,0.5], lower in y∈[0.5,1]).
	//   isDualParaboloid = false : the slice contains a single paraboloid filling
	//                              the whole y∈[0,1] (hemi).
	//   Every tap is held inside its own paraboloid's rim, so it never reads the
	//   other half or the empty corners of the slice.
	float SampleParaboloidShadow(uint shadowIndex, float2 sampleUV, float depth, float2x2 rotationMatrix, bool isDualParaboloid, float tileScale, float4 atlasRect, uint sampleCount, float pcfRadius)
	{
		const bool useAtlas = atlasRect.x > 0.0;
		float2 clampLo, clampHi;
		GetShadowTapClamp(useAtlas, atlasRect, tileScale, clampLo, clampHi);
		const bool lowerHalf = isDualParaboloid && sampleUV.y >= 0.5;
		const float rimRadius = GetParaboloidRimRadius(useAtlas, atlasRect, tileScale, isDualParaboloid);
		[branch] if (sampleCount <= 1) return SampleShadowTapBilinear(shadowIndex, ClampToParaboloid(sampleUV, lowerHalf, isDualParaboloid, rimRadius), depth, useAtlas, atlasRect, tileScale, clampLo, clampHi);
		float shadow;
		[branch] if (useAtlas)
			shadow = SampleParaboloidShadowTaps(shadowIndex, sampleUV, depth, rotationMatrix, isDualParaboloid, tileScale, atlasRect, pcfRadius, clampLo, clampHi, lowerHalf, rimRadius, true);
		else shadow = SampleParaboloidShadowTaps(shadowIndex, sampleUV, depth, rotationMatrix, isDualParaboloid, tileScale, atlasRect, pcfRadius, clampLo, clampHi, lowerHalf, rimRadius, false);
		return shadow / 8.0;
	}

	// In full-slice paraboloid UV like PCFRadius2D: TileUV / AtlasUV scale it into the tile, so it spans the same angle on every tile class.
	static const float SoftShadowSearchRadius = 0.012;
	static const float SoftShadowMaxRadius = 0.03;
	static const float ParaboloidUVPerRadian = 0.25;

	// PCF radius for a contact-hardened edge: wider the farther the receiver lies behind the blockers in front of it,
	// for a light whose source radius is sourceRadius of its range; the stock radius when the search finds no blocker.
	float GetParaboloidSoftRadius(uint shadowIndex, float2 sampleUV, float depth, float sourceRadius, float2x2 rotationMatrix, bool isDualParaboloid, float tileScale, float4 atlasRect)
	{
		const bool useAtlas = atlasRect.x > 0.0;
		float2 clampLo, clampHi;
		GetShadowTapClamp(useAtlas, atlasRect, tileScale, clampLo, clampHi);
		const bool lowerHalf = isDualParaboloid && sampleUV.y >= 0.5;
		const float rimRadius = GetParaboloidRimRadius(useAtlas, atlasRect, tileScale, isDualParaboloid);
		float4 depths = GatherShadowDepths(shadowIndex, ClampToParaboloid(sampleUV, lowerHalf, isDualParaboloid, rimRadius), useAtlas, atlasRect, tileScale, clampLo, clampHi);
		float4 blocks = float4(depths < depth);
		float blockerSum = dot(depths, blocks);
		float blockerCount = dot(blocks, 1.0);
		[loop] for (int i = 0; i < 8; i++)
		{
			float2 uv = ClampToParaboloid(sampleUV + mul(Random::SpiralSampleOffsets8[i], rotationMatrix) * SoftShadowSearchRadius, lowerHalf, isDualParaboloid, rimRadius);
			depths = GatherShadowDepths(shadowIndex, uv, useAtlas, atlasRect, tileScale, clampLo, clampHi);
			blocks = float4(depths < depth);
			blockerSum += dot(depths, blocks);
			blockerCount += dot(blocks, 1.0);
		}
		float radius = PCFRadius2D;
		[branch] if (blockerCount >= 1.0)
		{
			const float blockerDepth = max(blockerSum / blockerCount, 1e-4);
			const float penumbraAngle = SharedData::lightLimitFixSettings.SoftShadowScale * sourceRadius * (depth - blockerDepth) / (blockerDepth * max(depth, 1e-4));
			radius = clamp(penumbraAngle * ParaboloidUVPerRadian, PCFRadius2D, SoftShadowMaxRadius);
		}
		return radius;
	}

	float GetOmnidirectionalShadow(ShadowLightData shadowLightData, uint shadowIndex, float4 positionLS, float2x2 rotationMatrix, uint sampleCount, float sourceRadius)
	{
		// ShadowLightParam.x:
		//   0 = spot/frustum (handled in GetShadowLightShadow before reaching here)
		//   1 = hemisphere   — engine renders ONE paraboloid filling the slice
		//   2 = omnidirectional (dual paraboloid) — TWO paraboloids stacked in slice
		//
		// Verified against kSHADOWMAPS slice contents in RenderDoc: hemi slices show
		// a single continuous depth gradient across y=0.5 with no seam, while omni
		// slices show two distinct paraboloid renderings stacked. Treating hemi
		// like omni applies a Y-axis compression / mirror that visibly distorts
		// (the "inverted or rotated 90°" symptom).
		const bool isOmni = (shadowLightData.ShadowLightParam.x == 2);

		bool lowerHalf = positionLS.z < 0;

		// Hemi only renders the +Z paraboloid; behind the light has no shadow data.
		// Returning 1.0 (fully lit) lets the light's own attenuation handle falloff
		// for points the engine never wrote shadow data for.
		if (!isOmni && lowerHalf)
			return 1.0;

		positionLS.xyz /= positionLS.w;

		float3 posOffset = lowerHalf ? float3(0, 0, -1) : float3(0, 0, 1);
		float3 lightDirection = normalize(normalize(positionLS.xyz) + posOffset);
		float2 sampleUV = lightDirection.xy / lightDirection.z * 0.5 + 0.5;

		// Y compression only applies to omni's dual layout. Hemi fills the whole
		// slice so its sampleUV.y stays in [0, 1] directly.
		if (isOmni)
			sampleUV.y = lowerHalf ? 1.0 - 0.5 * sampleUV.y : 0.5 * sampleUV.y;

		const float tileScale = GetTileScale(shadowLightData);
		float depth = saturate(length(positionLS.xyz) / shadowLightData.ShadowLightParam.y);
		// Bias scales with the tile's texel size, matching the spot path.
		depth -= shadowLightData.ShadowLightParam.z / tileScale;

		float pcfRadius = PCFRadius2D;
		[branch] if (sourceRadius > 0.0 && SharedData::lightLimitFixSettings.SoftShadowScale > 0.0 && sampleCount > 1)
			pcfRadius = GetParaboloidSoftRadius(shadowIndex, sampleUV, depth, sourceRadius / shadowLightData.ShadowLightParam.y, rotationMatrix, isOmni, tileScale, shadowLightData.AtlasRect);
		return SampleParaboloidShadow(shadowIndex, sampleUV, depth, rotationMatrix, isOmni, tileScale, shadowLightData.AtlasRect, sampleCount, pcfRadius);
	}

	/// A spotlight's falloff toward the edge of its cone at a position in its shadow projection: 1 on its axis, 0 at the edge and outside.
	float GetSpotlightFalloff(float4 positionLS)
	{
		positionLS.xy /= positionLS.w;
		return saturate(1.0 - dot(positionLS.xy, positionLS.xy));
	}

	// Single-assignment of hasCoverage at function entry keeps FXC's flow
	// analyser quiet: prior versions used an early-return overflow guard
	// that wrote hasCoverage on two paths, which tripped X4000 "potentially
	// uninitialized" warnings at the post-merge point across 360 permutations
	// (both `out` and `inout` signatures hit the same false positive).
	//
	// Overflow handling: `shadowIndex >= ShadowMapSlots` can occur transiently
	// when a light was promoted to shadow on a frame where the texture-array
	// allocation hadn't extended to cover it yet. StructuredBuffer reads beyond
	// declared bounds return zero per the D3D11 spec, so the Shadows[shadowIndex]
	// read is safe -- it falls into the `ShadowLightParam.y == 0` branch below
	// and returns 1.0. The `hasCoverage` flag tells the caller whether the
	// sample was real, so suppression still works correctly upstream.
	float GetShadowLightShadow(uint shadowIndex, float3 worldPositionWS, float2x2 rotationMatrix, uint sampleCount, float sourceRadius, out bool hasCoverage)
	{
		hasCoverage = shadowIndex < SharedData::lightLimitFixSettings.ShadowMapSlots;

		ShadowLightData shadowLightData = Shadows[shadowIndex];

		float result = 1.0;
		[branch] if (shadowLightData.ShadowLightParam.y <= 0)
		{
			result = shadowLightData.ShadowLightParam.y == 0 ? 1.0 : 0.0;
		}
		else
		{
			float4 positionLS = mul(shadowLightData.ShadowProj, float4(worldPositionWS, 1));

			[branch] if (shadowLightData.ShadowLightParam.x == 0)
			{
				float shadowBaseVisibility = GetSpotlightShadow(shadowLightData, shadowIndex, positionLS, rotationMatrix, sampleCount);
				float spotFalloff = GetSpotlightFalloff(positionLS);

				// Spotlight shadows define the light's footprint and must not fade toward fully lit.
				result = shadowBaseVisibility * spotFalloff;
			}
			else
			{
				float rawShadow = GetOmnidirectionalShadow(shadowLightData, shadowIndex, positionLS, rotationMatrix, sampleCount, sourceRadius);
				// Blend toward fully lit while the shadow fades in after this caster
				// first gained a shadow slot, so the shadow eases in instead of
				// popping on top of a light that was already visible.
				result = lerp(1.0, rawShadow, shadowLightData.FadeParam.x);
			}
		}
		return result;
	}

	float GetShadowLightShadow(uint shadowIndex, float3 worldPositionWS, float2x2 rotationMatrix, uint sampleCount, out bool hasCoverage)
	{
		return GetShadowLightShadow(shadowIndex, worldPositionWS, rotationMatrix, sampleCount, 0.0, hasCoverage);
	}

	float GetShadowLightShadow(uint shadowIndex, float3 worldPositionWS, float2x2 rotationMatrix, out bool hasCoverage)
	{
		return GetShadowLightShadow(shadowIndex, worldPositionWS, rotationMatrix, 8u, 0.0, hasCoverage);
	}

	/// Where a shadow light reaches when its shadow map is not sampled: 0 for a suppressed light and outside a spotlight's cone, else 1.
	float GetShadowLightFootprint(uint shadowIndex, float3 worldPositionWS)
	{
		ShadowLightData shadowLightData = Shadows[shadowIndex];
		if (shadowLightData.ShadowLightParam.y < 0)
			return 0.0;
		if (shadowLightData.ShadowLightParam.x != 0 || shadowLightData.ShadowLightParam.y == 0)
			return 1.0;
		float4 positionLS = mul(shadowLightData.ShadowProj, float4(worldPositionWS, 1));
		return positionLS.w > 0 ? GetSpotlightFalloff(positionLS) : 0.0;
	}
	float GetRasterLightShadow(Light light, float3 worldPositionWS, float2x2 rotationMatrix, uint samples, float sourceRadius, out bool coverage)
	{
		coverage = false;
		if (light.nativeSpot.w < 0.0f)
			return 1.0f;
		float result = GetShadowLightShadow(light.shadowMapIndex, worldPositionWS, rotationMatrix, samples, sourceRadius, coverage);
		if (light.nativeSpot.w > 0.0f && coverage) {
			float footprint = GetShadowLightFootprint(light.shadowMapIndex, worldPositionWS);
			return footprint > 1e-5f ? saturate(result / footprint) : 1.0f;
		}
		return result;
	}
}
