#include "SnowDeformation/BlanketRaise.hlsli"
#include "SnowDeformation/Surface.hlsli"
#include "SnowDeformation/UpdateParams.hlsli"

Texture2D<float> Field : register(t0);
SamplerState FieldSampler : register(s0);
RWBuffer<float> Depths : register(u0);

float FieldAt(float2 windowPosition)
{
	float2 texel = windowPosition / Control.z + float2(OriginCell.xy & (FIELD_TEXELS - 1)) + 0.5;
	float2 fromCentre = abs(windowPosition - Probe.x);
	float fade = 1.0 - saturate((max(fromCentre.x, fromCentre.y) - Probe.y) * Probe.z);
	return SDSnowOnlyLinear(Field, texel) * fade;
}

[numthreads(64, 1, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const uint i = dispatchID.x;
	if (i >= min((uint)Control.y, (uint)MAX_STAMPS))
		return;

	const float4 stamp = Stamps[i];
	// Dropped-item probes use the real support point, not the actor's averaged footprint.
	// Only a positive blanket can enable snow support; include any rendered depression
	// there, even when the packed displacement carries a different material tag.
	if (StampSurface[i].w == -1.0) {
		const float2 texel = stamp.xy / Control.z + float2(OriginCell.xy & (FIELD_TEXELS - 1)) + 0.5;
		const float2 fromCentre = abs(stamp.xy - Probe.x);
		const float fade = 1.0 - saturate((max(fromCentre.x, fromCentre.y) - Probe.y) * Probe.z);
		const float raise = RaiseAt(stamp.xy + float2(OriginCell.xy) * Control.z, FieldSampler);
		const float field = Field.SampleLevel(FieldSampler, texel / FIELD_TEXELS, 0) * fade;
		Depths[i] = raise > 0.0 ? min(max(-field, 0.0), raise) : 0.0;
		Depths[MAX_STAMPS + i] = raise;
		return;
	}
	const float4 shape = StampShape[i];
	const float halfLength = max(stamp.z, 1e-3);
	const float2 forward = shape.z > 0.0 ? normalize(shape.xy) : float2(1.0, 0.0);
	const float2 right = float2(-forward.y, forward.x);
	const float halfWidth = shape.z > 0.0 ? max(shape.z, 1e-3) : halfLength;

	float height = 0.0;
	[unroll] for (int y = 0; y < 4; y++)
	{
		[unroll] for (int x = 0; x < 4; x++)
		{
			const float2 offset = (float2(x, y) - 1.5) * (Probe.w / 1.5);
			height += FieldAt(stamp.xy + forward * (offset.x * halfLength) + right * (offset.y * halfWidth));
		}
	}
	Depths[i] = max(-height / 16.0, 0.0);
	Depths[MAX_STAMPS + i] = RaiseAt(stamp.xy + float2(OriginCell.xy) * Control.z, FieldSampler);
}
