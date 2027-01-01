#ifndef LOD_SHADOWS_HLSLI
#define LOD_SHADOWS_HLSLI

#include "Common/LodLandscape.hlsli"
#include "Common/ShadowCoverage.hlsli"

namespace LODShadows
{
	static const uint MapCount = 3;
	static const uint DepthSliceCount = MapCount * 3;
	static const float BorderWidth = 0.05;
	static const float MinReceiverPlaneCosine = 1e-4;
	static const float MinReceiverPlaneDepth = 1e-20;
	static const float MinMaskWeight = 1e-6;
	static const float MaskDepthSensitivity = 128.0;
	static const float MinMaskDepth = 1.0;
	static const uint RayFallback = MapCount;
	static const uint RayUnshadowed = MapCount + 1;
	static const uint RayOccluded = MapCount + 2;
	static const uint HardwareComparison = 1;
	static const uint RayBounds = 2;
	static const float BoundsDepthEpsilon = 1.0 / 65535.0;
	struct RayProjection
	{
		float3 start;
		float3 end;
		float4 parameters;
		float3 historyStart;
		float3 historyEnd;
		float3 historyParameters;
		float2 visibility;
		uint mode;
	};
	struct MapData
	{
		row_major float4x4 worldToClip;
		float4 parameters;
		float4 filter;
		row_major float4x4 historyWorldToClip;
		float4 history;
	};
// Pixel shaders need their own pair (landscape seams own t117/t118); compute passes overwrite t56/t57.
#if defined(PSHADER)
	Texture2DArray<float> DepthMaps : register(t56);
#else
	Texture2DArray<float> DepthMaps : register(t117);
#endif
#if defined(EFFECT) && defined(PSHADER)
	cbuffer EffectMapData : register(b7)
	{
		MapData Maps[MapCount];
	};
#elif defined(PSHADER)
	StructuredBuffer<MapData> Maps : register(t57);
#else
	StructuredBuffer<MapData> Maps : register(t118);
#endif
	Texture2D<float4> FilteredMask : register(t75);
#if defined(EFFECT) && defined(PSHADER)
	Texture2DArray<float2> RayDepthBounds : register(t34);

	float GetRayVisibility(float3 start, float3 end, float slice, float bias, float texelSize)
	{
		uint width, height, layers, levels;
		RayDepthBounds.GetDimensions(0, width, height, layers, levels);
		float2 lower = (min(start.xy, end.xy) - texelSize) * width;
		float2 upper = (max(start.xy, end.xy) + texelSize) * width;
		uint2 a = uint2(clamp(lower, 0.0, width - 1.0));
		uint2 b = uint2(clamp(upper, 0.0, width - 1.0));
		uint2 span = b - a;
		uint mip = min(levels - 1, uint(firstbithigh(max(max(span.x, span.y), 1u))));
		a >>= mip;
		b >>= mip;
		uint parent = any(b - a > 1);
		a >>= parent;
		b >>= parent;
		mip += parent;
		float2 p = RayDepthBounds.Load(int4(a, slice, mip));
		float2 q = p;
		[branch] if (b.x != a.x) q = RayDepthBounds.Load(int4(b.x, a.y, slice, mip));
		float2 r = p;
		float2 s = q;
		[branch] if (b.y != a.y)
		{
			r = RayDepthBounds.Load(int4(a.x, b.y, slice, mip));
			s = r;
			[branch] if (b.x != a.x) s = RayDepthBounds.Load(int4(b, slice, mip));
		}
		float nearest = min(min(p.x, q.x), min(r.x, s.x));
		float farthest = max(max(p.y, q.y), max(r.y, s.y));
		if (max(start.z, end.z) - bias + BoundsDepthEpsilon <= nearest)
			return 1.0;
		if (min(start.z, end.z) - bias - BoundsDepthEpsilon > farthest)
			return 0.0;
		return -1.0;
	}
#endif
#if defined(PSHADER)
	SamplerComparisonState ComparisonSampler : register(s14);
#endif

	bool ReplacesTerrainShadows()
	{
		return Maps[1].parameters.w > 0.0;
	}

	float GetObjectShadowWeight(float3 position, uint eyeIndex)
	{
		float endDistance = Maps[2].parameters.w;
		float depth = mul(FrameBuffer::CameraView[eyeIndex], float4(position, 1)).z;
		return endDistance > 0.0 ? smoothstep(endDistance * ShadowCoverage::NativeFadeStartFraction, endDistance, depth) : 1.0;
	}

	float4 MaskDepthWeight(float depth, float4 sampleDepth)
	{
		return exp2(abs(depth - sampleDepth) * -MaskDepthSensitivity);
	}

	float CompareBilinear(float2 uv, float slice, float depth, float2 depthGradient, float texelSize, SamplerState linearSampler)
	{
		float4 depths = DepthMaps.GatherRed(linearSampler, float3(uv, slice));
		float2 fraction = frac(uv / texelSize - 0.5);
		float4 receiverDepths = mad(float4(depthGradient.y, depthGradient.x + depthGradient.y, depthGradient.x, 0.0) - dot(depthGradient, fraction), texelSize, depth);
		float4 lit = step(receiverDepths, depths);
		float2 rows = mad(lit.zy - lit.wx, fraction.x, lit.wx);
		return mad(rows.y - rows.x, fraction.y, rows.x);
	}

	float FilterShadow(float3 worldPosition, float3 positionDx, float3 positionDy,
		SamplerState linearSampler, out float coverage, bool volume = false, float objectWeight = 1.0)
	{
		float shadow = 1.0;
		float remaining = 1.0;
		[branch] if (Maps[0].parameters.w > 0)
		{
			[loop] for (uint i = 0; i < MapCount && remaining > 0.0; ++i)
			{
				[branch] if (Maps[i].parameters.y == 0) continue;
				const bool hardwareComparison = volume && (uint(Maps[i].history.w) & HardwareComparison) != 0;
				const float mapWeight = Maps[i].history.z > 0.0 ? min(Maps[i].history.y, 1.0) : 1.0;
				float occlusion = 0.0;
				float mapCoverage = 0.0;
				// The map and the one before it, each with its objects and as it is far off.
				[loop] for (uint j = 0; j < 4; ++j)
				{
					const bool previous = j > 1;
					const bool distant = (j & 1) != 0;
					const float weight = (previous ? 1.0 - mapWeight : mapWeight) * (distant ? 1.0 - objectWeight : objectWeight);
					[branch] if (weight <= 0.0) continue;
					float4x4 worldToClip = Maps[i].worldToClip;
					[branch] if (previous)
						worldToClip = Maps[i].historyWorldToClip;
					const float3 clipPosition = mul(float4(worldPosition, 1.0), worldToClip).xyz;
					const float2 uv = mad(clipPosition.xy, float2(0.5, -0.5), 0.5);
					const float edge = min(min(uv.x, uv.y), min(1.0 - uv.x, 1.0 - uv.y));
					[branch] if (edge > 0.0 && clipPosition.z > 0.0 && clipPosition.z < 1.0)
					{
						const float slice = (previous ? Maps[i].history.x : Maps[i].parameters.x) + (distant ? DepthSliceCount : 0);
						const float depth = clipPosition.z - (previous ? Maps[i].filter.z : Maps[i].parameters.z);
						const float3 shadowDx = mul(positionDx, (float3x3)worldToClip) * float3(0.5, -0.5, 1.0);
						const float3 shadowDy = mul(positionDy, (float3x3)worldToClip) * float3(0.5, -0.5, 1.0);
						const float3 receiverPlane = cross(shadowDx, shadowDy);
						float2 depthGradient = 0.0;
						[branch] if (abs(receiverPlane.z) > MinReceiverPlaneCosine * length(receiverPlane))
							depthGradient = -receiverPlane.xy * sign(receiverPlane.z) / max(abs(receiverPlane.z), MinReceiverPlaneDepth);
						float visibility;
#if defined(PSHADER)
						[branch] if (hardwareComparison)
							visibility = DepthMaps.SampleCmpLevelZero(ComparisonSampler, float3(uv, slice), depth);
						else
#endif
							visibility = CompareBilinear(uv, slice, depth, depthGradient, Maps[i].filter.x, linearSampler);
						const float covered = saturate(edge / BorderWidth) * weight;
						occlusion += (1.0 - visibility) * covered;
						mapCoverage += covered;
					}
				}
				shadow -= occlusion * remaining;
				remaining *= 1.0 - mapCoverage;
			}
		}
		coverage = 1.0 - remaining;
		return shadow;
	}

	RayProjection PrepareRay(float3 startPosition, float3 endPosition, bool enabled)
	{
		RayProjection ray = (RayProjection)0;
		ray.mode = RayUnshadowed;
		ray.visibility = -1.0;
		[branch] if (enabled)
		{
			[loop] for (uint i = 0; i < MapCount; ++i)
			{
				MapData map = Maps[i];
				if (map.parameters.y == 0.0)
					continue;
				float3 start = mul(float4(startPosition, 1), map.worldToClip).xyz;
				float3 end = mul(float4(endPosition, 1), map.worldToClip).xyz;
				start.xy = start.xy * float2(0.5, -0.5) + 0.5;
				end.xy = end.xy * float2(0.5, -0.5) + 0.5;
				float3 lower = min(start, end);
				float3 upper = max(start, end);
				if (any(upper <= 0.0) || any(lower >= 1.0)) {
					[branch] if (map.history.z > 0.0 && map.history.y < 1.0)
					{
						float3 historyStart = mul(float4(startPosition, 1), map.historyWorldToClip).xyz;
						float3 historyEnd = mul(float4(endPosition, 1), map.historyWorldToClip).xyz;
						historyStart.xy = historyStart.xy * float2(0.5, -0.5) + 0.5;
						historyEnd.xy = historyEnd.xy * float2(0.5, -0.5) + 0.5;
						if (all(max(historyStart, historyEnd) > 0.0) && all(min(historyStart, historyEnd) < 1.0)) {
							ray.mode = RayFallback;
							break;
						}
					}
					continue;
				}
				ray.mode = RayFallback;
				if (all(lower.xy >= BorderWidth) && all(upper.xy <= 1.0 - BorderWidth) && lower.z > 0.0 && upper.z < 1.0) {
					ray.mode = i;
					ray.start = start;
					ray.end = end;
					ray.parameters = float4(map.parameters.x, map.parameters.z, map.filter.x, map.filter.z);
					ray.historyParameters = float3(map.history.x, 1.0, map.history.w);
					[branch] if (map.history.z > 0.0 && map.history.y < 1.0)
					{
						ray.historyStart = mul(float4(startPosition, 1), map.historyWorldToClip).xyz;
						ray.historyEnd = mul(float4(endPosition, 1), map.historyWorldToClip).xyz;
						ray.historyStart.xy = ray.historyStart.xy * float2(0.5, -0.5) + 0.5;
						ray.historyEnd.xy = ray.historyEnd.xy * float2(0.5, -0.5) + 0.5;
						float3 historyLower = min(ray.historyStart, ray.historyEnd);
						float3 historyUpper = max(ray.historyStart, ray.historyEnd);
						if (all(historyLower.xy >= BorderWidth) && all(historyUpper.xy <= 1.0 - BorderWidth) && historyLower.z > 0.0 && historyUpper.z < 1.0)
							ray.historyParameters.y = map.history.y;
						else
							ray.mode = RayFallback;
					}
				}
				break;
			}
		}
#if defined(EFFECT) && defined(PSHADER)
		[branch] if (ray.mode < MapCount && (uint(ray.historyParameters.z) & RayBounds) != 0)
		{
			ray.visibility.x = GetRayVisibility(ray.start, ray.end, ray.parameters.x, ray.parameters.y, ray.parameters.z);
			if (ray.historyParameters.y < 1.0)
				ray.visibility.y = GetRayVisibility(ray.historyStart, ray.historyEnd, ray.historyParameters.x, ray.parameters.w, ray.parameters.z);
			if (ray.visibility.x == 0.0 && (ray.historyParameters.y >= 1.0 || ray.visibility.y == 0.0))
				ray.mode = RayOccluded;
		}
#endif
		return ray;
	}

	float CompareRayDepth(float3 position, float slice, float bias, float texelSize, bool hardware, SamplerState linearSampler)
	{
		float visibility;
#if defined(PSHADER)
		[branch] if (hardware)
			visibility = DepthMaps.SampleCmpLevelZero(ComparisonSampler, float3(position.xy, slice), position.z - bias);
		else
#endif
			visibility = CompareBilinear(position.xy, slice, position.z - bias, 0.0, texelSize, linearSampler);
		return visibility;
	}

	float SampleRay(RayProjection ray, float t, float3 worldPosition, SamplerState linearSampler)
	{
		float visibility = 1.0;
		[branch] if (ray.mode == RayOccluded)
			visibility = 0.0;
		else[branch] if (ray.mode < MapCount)
		{
			visibility = ray.visibility.x;
			[branch] if (visibility < 0.0)
			{
				float3 position = lerp(ray.start, ray.end, t);
				visibility = CompareRayDepth(position, ray.parameters.x, ray.parameters.y, ray.parameters.z, (uint(ray.historyParameters.z) & HardwareComparison) != 0, linearSampler);
			}
			[branch] if (ray.historyParameters.y < 1.0)
			{
				float previousVisibility = ray.visibility.y;
				[branch] if (previousVisibility < 0.0)
				{
					float3 previousPosition = lerp(ray.historyStart, ray.historyEnd, t);
					previousVisibility = CompareRayDepth(previousPosition, ray.historyParameters.x, ray.parameters.w, ray.parameters.z, (uint(ray.historyParameters.z) & HardwareComparison) != 0, linearSampler);
				}
				visibility = lerp(previousVisibility, visibility, ray.historyParameters.y);
			}
		}
		else[branch] if (ray.mode == RayFallback)
		{
			float coverage;
			visibility = FilterShadow(worldPosition, 0.0, 0.0, linearSampler, coverage, true);
		}
		return visibility;
	}

	float GetShadow(float3 worldPosition, SamplerState linearSampler, uint eyeIndex, bool surface, out float coverage)
	{
		coverage = 0.0;
		float visibility = 1.0;
		bool maskValid = false;
		float objectWeight = 1.0;
		float3 positionDx = 0.0;
		float3 positionDy = 0.0;
#if defined(PSHADER) && !defined(DISTANT_TREE) && !defined(EFFECT)
		if (surface) {
			positionDx = ddx(worldPosition);
			positionDy = ddy(worldPosition);
#	if defined(DEFERRED)
			float3 relativePosition = worldPosition - FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
			objectWeight = GetObjectShadowWeight(relativePosition, eyeIndex);
			float4 positionCS = mul(FrameBuffer::CameraViewProj[eyeIndex], float4(relativePosition, 1));
			float2 uv = positionCS.xy / positionCS.w * float2(0.5, -0.5) + 0.5;
			bool matchingDepth = true;
#		if defined(LODLANDSCAPE) || defined(LODLANDNOISE)
			// The distant terrain depth offset must not become a displaced shadow receiver.
			matchingDepth = FrameBuffer::ToStandardClipZ(positionCS, FrameBuffer::IsReverseProjection(eyeIndex)) <= LodLandscape::DepthBiasStart;
#		endif
			[branch] if (Maps[0].filter.w > 0.0 && matchingDepth)
			{
				float2 dimensions = float2(Maps[1].filter.w, Maps[2].filter.w);
				float2 pixel = Stereo::ConvertToStereoUV(uv, eyeIndex) * dimensions - 0.5;
				float2 fraction = frac(pixel);
				float depth = log2(max(MinMaskDepth, mul(FrameBuffer::CameraView[eyeIndex], float4(relativePosition, 1)).z));
				int2 lower = 0;
				int2 upper = int2(dimensions) - 1;
#		if defined(VR)
				lower.x = eyeIndex * int(dimensions.x / 2);
				upper.x = lower.x + int(dimensions.x / 2) - 1;
#		endif
				const int2 first = clamp(int2(floor(pixel)), lower, upper);
				const int2 last = clamp(int2(floor(pixel)) + 1, lower, upper);
				const float3 texel00 = FilteredMask.Load(int3(first, 0)).xyz;
				const float3 texel10 = FilteredMask.Load(int3(last.x, first.y, 0)).xyz;
				const float3 texel01 = FilteredMask.Load(int3(first.x, last.y, 0)).xyz;
				const float3 texel11 = FilteredMask.Load(int3(last, 0)).xyz;
				const float4 weights = float2(1.0 - fraction.x, fraction.x).xyxy * float2(1.0 - fraction.y, fraction.y).xxyy *
				                       MaskDepthWeight(depth, float4(texel00.z, texel10.z, texel01.z, texel11.z));
				const float weight = dot(weights, 1.0);
				if (weight > MinMaskWeight) {
					const float2 filtered = mad(texel00.xy, weights.x, mad(texel10.xy, weights.y, mad(texel01.xy, weights.z, texel11.xy * weights.w))) / weight;
					visibility = filtered.x;
					coverage = filtered.y;
					maskValid = true;
				}
			}
#	endif
		}
#endif
		[branch] if (!maskValid)
			visibility = FilterShadow(worldPosition, positionDx, positionDy, linearSampler, coverage, !surface, objectWeight);
		return visibility;
	}
}
#endif
