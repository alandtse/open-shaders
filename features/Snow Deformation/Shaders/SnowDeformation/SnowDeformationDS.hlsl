#include "SnowDeformation/Common.hlsli"
#include "SnowDeformation/PackedSnow.hlsli"

#define SD_INTERPOLATE(member) output.member = patch[0].member * bary.x + patch[1].member * bary.y + patch[2].member * bary.z

[domain("tri")] DomainOutput main(PatchConstants constants, float3 bary : SV_DomainLocation, const OutputPatch<ControlPoint, 3> patch) {
	DomainOutput output;

	uint eye = PatchEye(constants);
	precise float4 clipPosition = UndoVRRemap(SDInterpolateClipPosition(patch[0].Position, patch[1].Position, patch[2].Position, bary), eye);
	precise float2 windowPosition = ToWindow(ToCameraRelative(clipPosition, eye), eye);
	const SDMaterial material = SDMaterialAt(windowPosition + MaterialOrigin.xy, MaterialOrigin.z, FieldSampler);
	float flatSnow;
	float potential;
	precise float raise = BlanketRawAt(windowPosition, material, flatSnow, potential);
	precise float fade = BlanketFadeAt(windowPosition);
	precise float2 field = SurfaceField(windowPosition, material);
	precise float displacement = SDSurfaceHeight(raise, field, fade, flatSnow);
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
	const float baseAmount = PackedSnow::Amount(field.y);
	float groundAmount = 0.0;
	[unroll] for (uint kind = 1; kind < 7; ++kind)
		groundAmount += SDMaterialWeight(material, kind) * PackedSnow::GroundWetness[kind];
	const float remainingSnow = SDRemainingSnow(raise, field.x);
	const float blanketAmount = raise > 0.0 ? PackedSnow::Amount(field.x) * saturate(remainingSnow / PackedSnow::FullDepth) * fade : PackedSnow::Amount(SDFlatSnowHeight(field.x, flatSnow)) * fade;
	output.LandBlendWeights2.z = blanketAmount;
	output.PreviousWorldPosition.w = baseAmount * material.first.x;
	// Encode the burial payload on every vertex of a raised-blanket draw.
	if (BlanketParams.z > 0.5 && BlanketWindow.z <= 0.5)
		output.ModelPosition.zw = SDBurialInterpolants(potential, remainingSnow, fade);
	else
		output.ModelPosition.w = SDBurialBlend(potential, remainingSnow, fade);
	output.WorldPosition.w = baseAmount * groundAmount;

	float2 gradient = 0.0;
	const bool fieldActive = ActivityAt(windowPosition) > 0.0;
	[branch] if (fieldActive || (BlanketParams.z > 0.5 && BlanketWindow.z <= 0.5))
	{
		const float gradientStep = GradientStep(windowPosition);
		const float2 dx = float2(gradientStep, 0.0);
		const float2 dy = float2(0.0, gradientStep);
		// Inactive tiles still have physical blanket slopes, including at its edges.
		// The activity map includes the filtering halo of neighbouring field tiles.
		[branch] if (fieldActive)
		{
			gradient = float2(SampleDisplacement(windowPosition + dx) - SampleDisplacement(windowPosition - dx),
				SampleDisplacement(windowPosition + dy) - SampleDisplacement(windowPosition - dy));
		}
		else
		{
			gradient = float2(BlanketAt(windowPosition + dx) - BlanketAt(windowPosition - dx),
				BlanketAt(windowPosition + dy) - BlanketAt(windowPosition - dy));
		}
		gradient *= 0.5 / gradientStep;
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
