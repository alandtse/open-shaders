#include "GrassCollision/GrassCollisionBend.hlsli"

namespace GrassCollision
{
	void ApplySampledDeformation(
		VS_INPUT input, float3 currentPosition, float3 previousPosition, float3 instanceRoot,
		float4 currentField, float4 previousField, float4x4 worldMatrix, float4x4 previousWorldMatrix,
		out float3 displacement, out float3 previousDisplacement,
		out float3 bendAxis, out float bendAngle)
	{
		float normalizedHeight = saturate(input.Color.w);
		float bendWeight = normalizedHeight * normalizedHeight;
		float compressionWeight = CompressionWeight(normalizedHeight);
		// Undo the vertex-height weight to estimate the scaled height of the whole grass blade.
		float instanceUpScale = length(float3(input.InstanceData2.z, input.InstanceData3.z, input.InstanceData3.w));
		float vertexHeight = abs(input.Position.z * (input.InstanceData4.y * ScaleMask.z + 1.0)) * instanceUpScale;
		compressionWeight = LimitCompressionHeight(compressionWeight, normalizedHeight, vertexHeight);

		displacement = CalculateDisplacement(
			currentPosition, instanceRoot, currentField, bendWeight, compressionWeight,
			currentField.w, worldMatrix, bendAxis, bendAngle);
		float3 previousBendAxis;
		float previousBendAngle;
		previousDisplacement = CalculateDisplacement(
			previousPosition, instanceRoot, previousField, bendWeight, compressionWeight,
			previousField.w, previousWorldMatrix, previousBendAxis, previousBendAngle);
	}

	void ApplyDeformation(
		VS_INPUT input, float3 currentPosition, float3 previousPosition,
		out float3 displacement, out float3 previousDisplacement,
		out float3 bendAxis, out float bendAngle)
	{
		float3 currentRootWorld = mul(World[0], float4(input.InstanceData1.xyz, 1.0)).xyz;
		float3 previousRootWorld = mul(PreviousWorld[0], float4(input.InstanceData1.xyz, 1.0)).xyz;
		float4 currentField = SampleCurrentDeformation(currentRootWorld.xy);
		float4 previousField = SamplePreviousDeformation(previousRootWorld.xy);
		currentField.w = smoothstep(FADE_DISTANCE, 0.0, length(currentRootWorld));
		previousField.w = smoothstep(FADE_DISTANCE, 0.0, length(previousRootWorld));
		ApplySampledDeformation(input, currentPosition, previousPosition, input.InstanceData1.xyz,
			currentField, previousField, World[0], PreviousWorld[0],
			displacement, previousDisplacement, bendAxis, bendAngle);
	}
}
