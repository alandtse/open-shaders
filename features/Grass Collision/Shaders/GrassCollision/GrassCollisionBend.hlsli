#ifndef __GRASS_COLLISION_BEND_HLSLI__
#define __GRASS_COLLISION_BEND_HLSLI__

#include "Common/GrassWind.hlsli"
#include "Common/Math.hlsli"
#include "Common/WindConstants.hlsli"
#include "GrassCollision/GrassCollisionField.hlsli"

namespace GrassCollision
{
	float3 CalculateDisplacement(
		float3 modelPosition, float3 instanceRoot, float4 fieldSample, float bendWeight,
		float compressionWeight,
		float nearFactor, float4x4 worldMatrix, out float3 bendAxis, out float bendAngle)
	{
		float2 worldBend = fieldSample.xy;
		float worldBendMagnitude = length(worldBend);
		float3 relativePosition = modelPosition - instanceRoot;
		float3 deformedPosition = relativePosition;
		bendAxis = float3(0.0, 1.0, 0.0);
		bendAngle = 0.0;
		if (worldBendMagnitude > EPSILON_WIND_RESPONSE && bendWeight > EPSILON_WIND_RESPONSE && nearFactor > EPSILON_WIND_RESPONSE) {
			float3 worldBendDirection = float3(worldBend / worldBendMagnitude, 0.0);
			float3 modelBendDirection = mul(transpose((float3x3)worldMatrix), worldBendDirection);
			modelBendDirection.z = 0.0;
			float modelDirectionLength = length(modelBendDirection);
			if (modelDirectionLength > EPSILON_WIND_RESPONSE) {
				modelBendDirection /= modelDirectionLength;
				bendAxis = cross(float3(0.0, 0.0, 1.0), modelBendDirection);
				bendAngle = worldBendMagnitude * bendWeight * nearFactor;
				deformedPosition = GrassWind::RotateVector(relativePosition, bendAxis, bendAngle);
			}
		}
		float compression = saturate(fieldSample.z) * compressionWeight * nearFactor;
		deformedPosition.z *= 1.0 - compression;
		return deformedPosition - relativePosition;
	}

	float CompressionWeight(float normalizedHeight)
	{
		float compressionReach = max(SharedData::grassCollisionData.CompressionHeight, 0.1);
		return smoothstep(0.0, compressionReach, normalizedHeight);
	}

	float LimitCompressionHeight(float compressionWeight, float normalizedHeight, float vertexHeight)
	{
		float bladeHeight = vertexHeight / max(normalizedHeight, EPSILON_WIND_HEIGHT);
		float maximumCompressibleHeight = max(
			SharedData::grassCollisionData.MaximumCompressibleGrassHeight, 1.0);
		float heightFade = min(maximumCompressibleHeight * 0.25, 16.0);
		compressionWeight *= 1.0 - smoothstep(
									   maximumCompressibleHeight - heightFade, maximumCompressibleHeight, bladeHeight);
		return compressionWeight;
	}
}
#endif
