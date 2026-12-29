#include "Common/Math.hlsli"
#include "Common/NativeShoreWave.hlsli"

#if !defined(SIMPLE) && !defined(STENCIL) && !defined(LOD)
#	define SPECULAR
#	define WADING_RT
#	if defined(LOCAL_SPECULAR)
#		define NUM_SPECULAR_LIGHTS 1
#	else
#		define NUM_SPECULAR_LIGHTS 0
#	endif
#endif
#include "Common/WaterVertex.hlsli"

struct Factors
{
	float edge[3] : SV_TessFactor;
	float inside: SV_InsideTessFactor;
};

#if defined(HULLSHADER)
float3 WorldPoint(VS_OUTPUT v)
{
#	if defined(STENCIL)
	return v.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[0].xyz;
#	else
	return v.WPosition.xyz + FrameBuffer::CameraPosAdjust[0].xyz;
#	endif
}

float Spacing(float3 lo, float3 hi)
{
	const float targetSpacing = 70;
	float spacing = DEPTH_SKY_SENTINEL;
	const float2 camera = FrameBuffer::CameraPosAdjust[0].xy;
	if (NativeShoreWave::Strength() <= 0 || distance(camera, clamp(camera, lo.xy, hi.xy)) >= NativeShoreWave::visibleRange.y)
		return spacing;
	[loop] for (uint i = 0; i < uint(ShoreControls.x); ++i)
	{
		const float4 base = ShoreSources[i].baseScale;
		const float3 d = base.xyz - clamp(base.xyz, lo, hi);
		const float reach = NativeShoreWave::radius * base.w;
		if (abs(d.z) <= NativeShoreWave::depthTolerance * base.w && dot(d.xy, d.xy) <= reach * reach)
			spacing = min(spacing, targetSpacing * base.w);
	}
	return spacing;
}

Factors Subdivide(InputPatch<VS_OUTPUT, 3> patch)
{
	const float maxSegments = 64;
	const float3 a = WorldPoint(patch[0]);
	const float3 b = WorldPoint(patch[1]);
	const float3 c = WorldPoint(patch[2]);
	const float3 lo = min(a, min(b, c));
	const float3 hi = max(a, max(b, c));
	Factors f;
	// Edges must depend only on their endpoints, including where two different water draws meet.
	[unroll] for (uint i = 0; i < 3; ++i)
	{
		const float3 p = WorldPoint(patch[(i + 1) % 3]);
		const float3 q = WorldPoint(patch[(i + 2) % 3]);
		const float spacing = Spacing(min(p, q), max(p, q));
		f.edge[i] = exp2(ceil(log2(clamp(length(q.xy - p.xy) / spacing, 1, maxSegments))));
	}
	f.inside = clamp(ceil(length(hi.xy - lo.xy) / Spacing(lo, hi)), 1, maxSegments);
	return f;
}

[domain("tri")]
	[partitioning("integer")]
	[outputtopology("triangle_cw")]
	[outputcontrolpoints(3)]
	[patchconstantfunc("Subdivide")] VS_OUTPUT
	main(InputPatch<VS_OUTPUT, 3> patch, uint id : SV_OutputControlPointID) {
		return patch[id];
	}

#elif defined(DOMAINSHADER)
#	define BLEND(field) (patch[0].field * bary.x + patch[1].field * bary.y + patch[2].field * bary.z)
[domain("tri")] VS_OUTPUT main(Factors factors, float3 bary : SV_DomainLocation, const OutputPatch<VS_OUTPUT, 3> patch) {
	VS_OUTPUT output;
	output.HPosition = BLEND(HPosition);
	output.NormalsScale = patch[0].NormalsScale;
#	if defined(STENCIL)
	output.WorldPosition = BLEND(WorldPosition);
	output.PreviousWorldPosition = BLEND(PreviousWorldPosition);
	const float3 world = output.WorldPosition.xyz + FrameBuffer::CameraPosAdjust[0].xyz;
	const float lift = NativeShoreWave::Lift(world, SharedData::Timer);
	output.WorldPosition.z += lift;
	output.PreviousWorldPosition.z += NativeShoreWave::Lift(world, ShoreControls.y);
#	else
	output.WPosition = BLEND(WPosition);
	const float3 world = output.WPosition.xyz + FrameBuffer::CameraPosAdjust[0].xyz;
#		if defined(VR)
	const float lift = NativeShoreWave::Lift(world, SharedData::Timer);
#		else
	const float lift = NativeShoreWave::Lift(world, SharedData::Timer, output.LiftGradient);
#		endif
	output.WPosition.z += lift;
	// A negative W retains the lift for reflection matching. Unmodified water vertices store a positive distance.
	output.WPosition.w = -lift;
	output.FogParam = BLEND(FogParam);
	output.TexCoord1 = BLEND(TexCoord1);
#		if !defined(LOD)
	output.TexCoord2 = BLEND(TexCoord2);
#			if !defined(LOCAL_SPECULAR)
	output.MPosition = BLEND(MPosition);
#			endif
#			if defined(SPECULAR)
	output.TexCoord3 = BLEND(TexCoord3);
#				if defined(FLOWMAP)
	output.TexCoord4 = patch[0].TexCoord4;
#				endif
#			endif
#		endif
#	endif
	output.HPosition += mul(FrameBuffer::CameraViewProj[0], float4(0, 0, lift, 0));
	return output;
}
#	undef BLEND
#endif
