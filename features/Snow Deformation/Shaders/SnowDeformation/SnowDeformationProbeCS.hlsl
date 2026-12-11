#include "SnowDeformation/BlanketRaise.hlsli"
#include "SnowDeformation/Surface.hlsli"
#include "SnowDeformation/UpdateParams.hlsli"

Texture2D<float2> Field : register(t0);
Texture2D<float2> CoarseField : register(t6);
SamplerState FieldSampler : register(s0);
RWBuffer<float> Depths : register(u0);

float2 FieldAt(float2 windowPosition, SDMaterial material)
{
	const float2 cell = SDWrappedGridCell(windowPosition, float2(OriginCell.xy & (FIELD_TEXELS - 1)), Control.z, FIELD_TEXELS);
	float2 fromCentre = abs(windowPosition - Probe.x);
	float fade = 1.0 - saturate((max(fromCentre.x, fromCentre.y) - Probe.y) * Probe.z);
	float2 fine = Field.SampleLevel(FieldSampler, SDGridUV(cell, 1.0 / FIELD_TEXELS), 0);
	float2 coarse = 0.0;
	if (Coarse.z > 0.0 && fade < 1.0) {
		const float2 coarsePosition = windowPosition + Coarse.xy;
		const float2 fromCoarse = abs(coarsePosition - Probe.x * 4.0);
		const float coarseFade = 1.0 - saturate((max(fromCoarse.x, fromCoarse.y) - Probe.y * 4.0) * (Probe.z / 4.0));
		const float2 coarseCell = SDWrappedGridCell(coarsePosition, float2(OriginCell.zw), (1.0 / Coarse.z), FIELD_TEXELS);
		coarse = CoarseField.SampleLevel(FieldSampler, SDGridUV(coarseCell, 1.0 / FIELD_TEXELS), 0) * coarseFade;
	}
	float2 value = lerp(coarse, fine, fade);
	if (material.valid < 0.5 || material.second.w >= 0.999)
		value.y = 0.0;
	return value;
}

[numthreads(64, 1, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const uint i = dispatchID.x;
	if (i >= min((uint)Control.y, (uint)MAX_STAMPS))
		return;

	const float4 stamp = Stamps[i];
	// Dropped-item probes use the real support point, not the actor's averaged footprint.
	// Only a positive blanket can enable snow support. Keep the terrain offset separate.
	if (StampSurface[i].w == -1.0) {
		const float2 world = stamp.xy + float2(OriginCell.xy) * Control.z;
		const SDMaterial material = SDMaterialAt(world - MaterialOrigin.xy, MaterialOrigin.z, FieldSampler);
		bool known;
		float procedural;
		const float rawRaise = RawRaiseAt(world, FieldSampler, material, known, procedural);
		const bool dryWithoutBlanket = MaterialOrigin.w <= 0.5 && Options.x <= 0.5 && material.valid > 0.5 && material.first.x <= 0.0;
		const float fade = RaiseFadeAt(world);
		const float raise = rawRaise * fade;
		const float2 field = FieldAt(stamp.xy, material);
		// Positive rims do not lift dropped objects above the undisturbed support plane.
		Depths[i] = max(raise - SDRemainingSnow(rawRaise, field.x) * fade, 0.0);
		Depths[MAX_STAMPS + i] = raise;
		Depths[2 * MAX_STAMPS + i] = field.y;
		Depths[3 * MAX_STAMPS + i] = (known || dryWithoutBlanket) ? 1.0 : 0.0;
		return;
	}
	const float4 shape = StampShape[i];
	const float halfLength = max(stamp.z, 1e-3);
	const float2 forward = shape.z > 0.0 ? normalize(shape.xy) : float2(1.0, 0.0);
	const float2 right = float2(-forward.y, forward.x);
	const float halfWidth = shape.z > 0.0 ? max(shape.z, 1e-3) : halfLength;

	const bool flatMode = BlanketShape.x <= 0.0 && Options.x > 0.5;
	float height = 0.0;
	[unroll] for (int y = 0; y < 4; y++)
	{
		[unroll] for (int x = 0; x < 4; x++)
		{
			const float2 offset = (float2(x, y) - 1.5) * (Probe.w / 1.5);
			const float2 position = stamp.xy + forward * (offset.x * halfLength) + right * (offset.y * halfWidth);
			const float2 world = position + float2(OriginCell.xy) * Control.z;
			const SDMaterial material = SDMaterialAt(world - MaterialOrigin.xy, MaterialOrigin.z, FieldSampler);
			bool known;
			float procedural;
			const float raise = RawRaiseAt(world, FieldSampler, material, known, procedural);
			// Sink only below the original Havok terrain, not relative to the blanket top.
			height += max(-SDSurfaceHeight(raise, FieldAt(position, material), RaiseFadeAt(world), flatMode ? procedural : 0.0), 0.0);
		}
	}
	Depths[i] = height / 16.0;
	const float2 world = stamp.xy + float2(OriginCell.xy) * Control.z;
	const SDMaterial material = SDMaterialAt(world - MaterialOrigin.xy, MaterialOrigin.z, FieldSampler);
	bool known;
	float procedural;
	const float raise = RawRaiseAt(world, FieldSampler, material, known, procedural);
	const float fade = RaiseFadeAt(world);
	const float2 centre = FieldAt(stamp.xy, material);
	Depths[MAX_STAMPS + i] = SDRemainingSnow(raise, centre.x) * fade;
	Depths[2 * MAX_STAMPS + i] = centre.y;
	Depths[3 * MAX_STAMPS + i] = raise * fade;
}
