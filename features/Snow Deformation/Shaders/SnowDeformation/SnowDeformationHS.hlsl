#include "SnowDeformation/Common.hlsli"

// Return the same faded potential used by the hull shader, plus unfaded coverage.
// A zero-potential sample cannot contribute raised snow, even with full material coverage.
float2 BlanketEdgeSampleAt(float2 windowPosition)
{
	float flatSnow;
	float coverage;
	float2 cellPosition;
	const float potential = BlanketSampleAt(windowPosition, flatSnow, coverage, cellPosition);
	return float2(potential * BlanketFadeAt(windowPosition), potential > 0.0 ? coverage : 0.0);
}

float EdgeFactor(float3 a, float3 b, uint eye, float endActivity, float2 blanketA, float2 blanketB)
{
	[flatten] if (SDEdgeReversed(float4(a, 0.0), float4(b, 0.0)))
	{
		float3 swap = a;
		a = b;
		b = swap;
	}

	precise float2 windowA = ToWindow(a, eye);
	precise float2 windowB = ToWindow(b, eye);
	precise float2 windowQuarter = lerp(windowA, windowB, 0.25);
	precise float2 windowHalf = lerp(windowA, windowB, 0.5);
	precise float2 windowThreeQuarter = lerp(windowA, windowB, 0.75);
	float activity = max(endActivity, max(ActivityAt(windowQuarter), max(ActivityAt(windowHalf), ActivityAt(windowThreeQuarter))));
	const float2 midBlanket = BlanketEdgeSampleAt(windowHalf);
	const float blanket = max(max(blanketA.x, blanketB.x), midBlanket.x);
	const float minCoverage = min(min(blanketA.y, blanketB.y), midBlanket.y);
	const float maxCoverage = max(max(blanketA.y, blanketB.y), midBlanket.y);
	const bool partialBlanket = minCoverage < 1.0 && maxCoverage > 0.0;

	precise float factor = 1.0;
	[branch] if (activity > 0.0 || blanket > 0.01)
	{
		precise float distance = length((a + b) * 0.5 - EYE_VALUE(EyePosition, eye).xyz);
		precise float edge = length(b - a);
		precise float pixelsPerUnit = DetailParams.x / max(distance, 1.0);
		precise float fineFactor = clamp(edge * min(TessParams.y, pixelsPerUnit * DetailParams.y), 1.0, TessParams.x);
		precise float blanketFactor = blanket > 0.01 ? min(clamp(edge * BlanketParams.w, 1.0, TessParams.x), fineFactor) : 1.0;
		factor = lerp(blanketFactor, max(blanketFactor, fineFactor), saturate(activity * min(RangeParams.w, pixelsPerUnit * DetailParams.z)));
		// The finest blanket-noise lattice has BLANKET_CELL spacing. Use at least
		// two subdivisions per lattice interval on edges with mixed coverage.
		// Round the floor upward before the existing nearest-power quantization.
		[branch] if (partialBlanket && blanket > 0.01)
		{
			const float noiseSpacing = BLANKET_CELL / 2.0;
			precise float noiseFactor = clamp(edge / noiseSpacing, 1.0, TessParams.x);
			factor = max(factor, exp2(ceil(log2(noiseFactor))));
		}
	}
	return clamp(exp2(round(log2(max(factor, 1.0)))), 1.0, TessParams.x);
}

bool IsPatchCulled(float4 p0, float4 p1, float4 p2, uint eye)
{
	float4 depthColumn = EYE_VALUE(DepthColumn, eye);
	precise float4 lower = depthColumn * -RangeParams.x;
	precise float4 upper = depthColumn * RangeParams.y;
	precise float4 corners[6] = { p0 + lower, p0 + upper, p1 + lower, p1 + upper, p2 + lower, p2 + upper };

	float4 outside = 1.0;
	bool inFront = true;
	[unroll] for (uint i = 0; i < 6; i++)
	{
		float4 corner = corners[i];
		inFront = inFront && corner.w > 0.0;
		outside *= float4(corner.x > corner.w, corner.x<-corner.w, corner.y> corner.w, corner.y < -corner.w);
	}
	return inFront && any(outside);
}

PatchConstants PatchConstantFunction(InputPatch<ControlPoint, 3> patch)
{
	PatchConstants output;
	output.Edges[0] = 0.0;
	output.Edges[1] = 0.0;
	output.Edges[2] = 0.0;
	output.Inside = 0.0;

#if defined(VR)
	uint eye = PatchEyeOf(patch[0], patch[1], patch[2]);
	output.Eye = eye;
#else
	uint eye = 0;
#endif
	float4 c0 = UndoVRRemap(patch[0].Position, eye);
	float4 c1 = UndoVRRemap(patch[1].Position, eye);
	float4 c2 = UndoVRRemap(patch[2].Position, eye);

	[branch] if (!IsPatchCulled(c0, c1, c2, eye))
	{
		float3 p0 = ToCameraRelative(c0, eye);
		float3 p1 = ToCameraRelative(c1, eye);
		float3 p2 = ToCameraRelative(c2, eye);

		const float2 w0 = ToWindow(p0, eye);
		const float2 w1 = ToWindow(p1, eye);
		const float2 w2 = ToWindow(p2, eye);
		const float a0 = ActivityAt(w0), a1 = ActivityAt(w1), a2 = ActivityAt(w2);
		const float2 b0 = BlanketEdgeSampleAt(w0), b1 = BlanketEdgeSampleAt(w1), b2 = BlanketEdgeSampleAt(w2);
		output.Edges[0] = EdgeFactor(p1, p2, eye, max(a1, a2), b1, b2);
		output.Edges[1] = EdgeFactor(p2, p0, eye, max(a2, a0), b2, b0);
		output.Edges[2] = EdgeFactor(p0, p1, eye, max(a0, a1), b0, b1);
		output.Inside = max(output.Edges[0], max(output.Edges[1], output.Edges[2]));
	}
	return output;
}

[domain("tri")]
	[partitioning("pow2")]
	[outputtopology("triangle_cw")]
	[outputcontrolpoints(3)]
	[patchconstantfunc("PatchConstantFunction")]
	[maxtessfactor(64.0)] ControlPoint
	main(InputPatch<ControlPoint, 3> patch, uint id : SV_OutputControlPointID) {
		return patch[id];
	}
