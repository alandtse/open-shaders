#ifndef __SNOW_DEFORMATION_BLANKET_RAISE_HLSLI__
#define __SNOW_DEFORMATION_BLANKET_RAISE_HLSLI__

#include "SnowDeformation/MaterialCoverage.hlsli"
#include "SnowDeformation/Surface.hlsli"
#include "SnowDeformation/UpdateParams.hlsli"

Texture2D<float4> BlanketRaise : register(t4);

float RaiseFadeAt(float2 worldPosition)
{
	return SDBlanketFade(worldPosition - float2(OriginCell.xy) * Control.z, BlanketFade);
}

// Unknown cells are not evidence of melted snow (e.g. during grid scrolling).
float RawRaiseAt(float2 worldPosition, SamplerState raiseSampler, SDMaterial material, out bool known, out float procedural)
{
	precise float2 cell = worldPosition * (1.0 / BLANKET_CELL);
	const int2 worldCell = (int2)floor(cell);
	const int2 inside = worldCell - BlanketCell.xy;
	known = false;
	procedural = 0.0;
	float raise = 0.0;
	[branch] if (MaterialOrigin.w > 0.5 && all(inside >= 0) && all(inside < BLANKET_TEXELS - 1))
	{
		// Reuse the floored cell from the validity check. Clear the ring-index
		// bits to obtain the period origin, retaining the fractional cell.
		const int2 periodOrigin = worldCell & ~(BLANKET_TEXELS - 1);
		precise float2 cellPosition = cell - float2(periodOrigin);
		const float4 data = BlanketRaise.SampleLevel(raiseSampler, SDGridUV(cellPosition, 1.0 / BLANKET_TEXELS), 0);
		known = data.w >= 0.999 && material.valid > 0.5;
		procedural = material.valid * saturate(data.z) * (1.0 - material.first.x);
		const float potential = SDBlanketHeight(data, material);
		const float coverage = saturate(max(material.first.x, data.z));
		raise = SDInitialBlanketHeight(coverage, potential, cellPosition);
	}
	return raise;
}

float RawRaiseAt(float2 worldPosition, SamplerState raiseSampler, out bool known, out float procedural)
{
	const int2 inside = (int2)floor(worldPosition * (1.0 / BLANKET_CELL)) - BlanketCell.xy;
	known = false;
	procedural = 0.0;
	[branch] if (MaterialOrigin.w <= 0.5 || any(inside < 0) || any(inside >= BLANKET_TEXELS - 1))
		return 0.0;
	const SDMaterial material = SDMaterialAt(worldPosition - MaterialOrigin.xy, MaterialOrigin.z, raiseSampler);
	return RawRaiseAt(worldPosition, raiseSampler, material, known, procedural);
}

float RawRaiseAt(float2 worldPosition, SamplerState raiseSampler, out bool known)
{
	float procedural;
	return RawRaiseAt(worldPosition, raiseSampler, known, procedural);
}

float RawRaiseAt(float2 worldPosition, SamplerState raiseSampler)
{
	bool known;
	return RawRaiseAt(worldPosition, raiseSampler, known);
}

float FlatSnowAt(float2 worldPosition, SamplerState raiseSampler)
{
	if (BlanketShape.x > 0.0 || Options.x <= 0.5)
		return 0.0;
	bool known;
	float procedural;
	RawRaiseAt(worldPosition, raiseSampler, known, procedural);
	return procedural;
}

float RaiseAt(float2 worldPosition, SamplerState raiseSampler)
{
	return RawRaiseAt(worldPosition, raiseSampler) * RaiseFadeAt(worldPosition);
}

#endif
