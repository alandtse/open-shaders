#include "SnowDeformation/Common.hlsli"

float EdgeFactor(float3 a, float3 b, uint eye, float endActivity, float endBlanket, float minEndBlanket)
{
	[flatten] if (a.x > b.x || (a.x == b.x && (a.y > b.y || (a.y == b.y && a.z > b.z))))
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
	const float midBlanket = BlanketPotentialAt(windowHalf);
	float blanket = max(endBlanket, midBlanket);

	precise float factor = 1.0;
	[branch] if (activity > 0.0 || blanket > 0.01)
	{
		precise float distance = length((a + b) * 0.5 - EYE_VALUE(EyePosition, eye).xyz);
		precise float edge = length(b - a);
		precise float pixelsPerUnit = DetailParams.x / max(distance, 1.0);
		precise float fineFactor = clamp(edge * min(TessParams.y, pixelsPerUnit * DetailParams.y), 1.0, TessParams.x);
		precise float blanketFactor = blanket > 0.01 ? clamp(edge * BlanketParams.w, 1.0, TessParams.x) : 1.0;
		// Procedural holes follow the existing user Triangle Size pixel budget,
		// without forcing finer tessellation than the original blanket spacing.
		// The activity-driven refinement below is unchanged for dynamic prints.
		const float fullHeight = max(RangeParams.y - RangeParams.x, 0.0);
		if (blanket > 0.01 && min(minEndBlanket, midBlanket) < fullHeight * 0.999)
			blanketFactor = min(blanketFactor, fineFactor);
		factor = lerp(blanketFactor, max(blanketFactor, fineFactor), saturate(activity * min(RangeParams.w, pixelsPerUnit * DetailParams.z)));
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
		const float b0 = BlanketPotentialAt(w0), b1 = BlanketPotentialAt(w1), b2 = BlanketPotentialAt(w2);
		output.Edges[0] = EdgeFactor(p1, p2, eye, max(a1, a2), max(b1, b2), min(b1, b2));
		output.Edges[1] = EdgeFactor(p2, p0, eye, max(a2, a0), max(b2, b0), min(b2, b0));
		output.Edges[2] = EdgeFactor(p0, p1, eye, max(a0, a1), max(b0, b1), min(b0, b1));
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
