#include "SnowDeformation/Common.hlsli"
#include "SnowDeformation/PackedSnow.hlsli"

#define SD_INTERPOLATE(member) output.member = patch[0].member * bary.x + patch[1].member * bary.y + patch[2].member * bary.z

[domain("tri")] DomainOutput main(PatchConstants constants, float3 bary : SV_DomainLocation, const OutputPatch<ControlPoint, 3> patch) {
	DomainOutput output;

	uint eye = PatchEye(constants);
	precise float4 clipPosition = UndoVRRemap(patch[0].Position * bary.x + patch[1].Position * bary.y + patch[2].Position * bary.z, eye);
	precise float2 windowPosition = ToWindow(ToCameraRelative(clipPosition, eye), eye);
	precise float raise = BlanketAt(windowPosition);
	precise float2 field = SurfaceField(windowPosition);
	precise float displacement = SDSurfaceHeight(raise, field);
	precise float4 displacedPosition = DisplaceClipPosition(clipPosition, displacement, eye);
	output.Position = ApplyVRRemap(displacedPosition, eye);
#if defined(VR)
	output.ClipDistance = output.CullDistance = DisplacedClipDistance(displacedPosition, ControlPointClip(patch[0]) * bary.x + ControlPointClip(patch[1]) * bary.y + ControlPointClip(patch[2]) * bary.z, eye);
#	if defined(DEPTH_ONLY)
	output.EyeIndex = patch[0].EyeIndex;
#	endif
#endif

#if !defined(DEPTH_ONLY)
	SD_INTERPOLATE(TexCoord0);
	SD_INTERPOLATE(TBN0);
	SD_INTERPOLATE(TBN1);
	SD_INTERPOLATE(TBN2);
	SD_INTERPOLATE(LandBlendWeights1);
	SD_INTERPOLATE(LandBlendWeights2);
	SD_INTERPOLATE(WorldPosition);
	SD_INTERPOLATE(PreviousWorldPosition);
	SD_INTERPOLATE(Color);
	SD_INTERPOLATE(FogParam);
	SD_INTERPOLATE(ModelPosition);

	output.WorldPosition.z += displacement;
	output.PreviousWorldPosition.z += displacement;
	const SDMaterial material = SDMaterialAt(windowPosition + MaterialOrigin.xy, MaterialOrigin.z, FieldSampler);
	const float baseAmount = PackedSnow::Amount(field.y);
	float groundAmount = 0.0;
	[unroll] for (uint kind = 1; kind < 7; ++kind)
		groundAmount += SDMaterialWeight(material, kind) * PackedSnow::GroundWetness[kind];
	const float blanketAmount = raise > 0.0 ? PackedSnow::Amount(field.x) : 0.0;
	output.LandBlendWeights2.z = blanketAmount;
	output.PreviousWorldPosition.w = baseAmount * material.first.x;
	output.ModelPosition.w = PackedSnow::BlanketPenetration(raise, SDRemainingSnow(raise, field.x));
	output.WorldPosition.w = baseAmount * groundAmount;

	float2 gradient = 0.0;
	[branch] if (ActivityAt(windowPosition) > 0.0)
	{
		float gradientStep = GradientStep(windowPosition);
		gradient = float2(
					   SampleDisplacement(windowPosition + float2(gradientStep, 0.0), BlanketAt(windowPosition + float2(gradientStep, 0.0))) - SampleDisplacement(windowPosition - float2(gradientStep, 0.0), BlanketAt(windowPosition - float2(gradientStep, 0.0))),
					   SampleDisplacement(windowPosition + float2(0.0, gradientStep), BlanketAt(windowPosition + float2(0.0, gradientStep))) - SampleDisplacement(windowPosition - float2(0.0, gradientStep), BlanketAt(windowPosition - float2(0.0, gradientStep)))) *
		           (0.5 / gradientStep);
	}

	float3 normal = float3(output.TBN0.z, output.TBN1.z, output.TBN2.z);
	[branch] if (dot(gradient, gradient) > 1e-8 && normal.z > 0.05 * length(normal))
	{
		float3 tangent = float3(output.TBN0.x, output.TBN1.x, output.TBN2.x);
		float3 bitangent = float3(output.TBN0.y, output.TBN1.y, output.TBN2.y);
		normal = normalize(normal);

		float3 displacedNormal = normalize(float3(normal.xy / normal.z - gradient, 1.0));
		float minZ = min(TessParams.w, normal.z);
		[flatten] if (displacedNormal.z < minZ)
			displacedNormal = float3(displacedNormal.xy * (sqrt(1.0 - minZ * minZ) / max(length(displacedNormal.xy), 1e-6)), minZ);
		float handedness = dot(cross(normal, tangent), bitangent) < 0.0 ? -1.0 : 1.0;
		float3 displacedTangent = tangent - displacedNormal * dot(displacedNormal, tangent);
		displacedTangent = dot(displacedTangent, displacedTangent) > 1e-8 ? normalize(displacedTangent) : normalize(cross(float3(0.0, 1.0, 0.0), displacedNormal));
		float3 displacedBitangent = cross(displacedNormal, displacedTangent) * handedness;

		output.TBN0 = float3(displacedTangent.x, displacedBitangent.x, displacedNormal.x);
		output.TBN1 = float3(displacedTangent.y, displacedBitangent.y, displacedNormal.y);
		output.TBN2 = float3(displacedTangent.z, displacedBitangent.z, displacedNormal.z);
	}
#endif

	return output;
}
