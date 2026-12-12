#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleRibbon.hlsli"
StructuredBuffer<uint> RibbonData : register(t6);

void BloodRibbonCurve(float3 a, float3 b, float3 c, float3 d, float t,
	out float3 position, out float3 tangent)
{
	float ab = max(sqrt(length(b - a)), EPSILON_DIVISION_COARSEST);
	float bc = max(sqrt(length(c - b)), EPSILON_DIVISION_COARSEST);
	float cd = max(sqrt(length(d - c)), EPSILON_DIVISION_COARSEST);
	float3 m0 = bc * ((b - a) / ab - (c - a) / (ab + bc) + (c - b) / bc);
	float3 m1 = bc * ((c - b) / bc - (d - b) / (bc + cd) + (d - c) / cd);
	float t2 = t * t, t3 = t2 * t;
	position = (2 * t3 - 3 * t2 + 1) * b + (t3 - 2 * t2 + t) * m0 +
	           (-2 * t3 + 3 * t2) * c + (t3 - t2) * m1;
	tangent = (6 * t2 - 6 * t) * b + (3 * t2 - 4 * t + 1) * m0 +
	          (-6 * t2 + 6 * t) * c + (3 * t2 - 2 * t) * m1;
}

VertexOutput RibbonVSMain(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
	VertexOutput output = (VertexOutput)0;
	uint localIndex, eye;
	SSPPUnpackInstance(instance, localIndex, eye);
	uint entry = RibbonQueueBase + localIndex * 4u;
	uint start = RibbonData[entry], end = RibbonData[entry + 1u], id = RibbonData[entry + 2u];
	static const float2 corners[6] = { float2(0, 0), float2(0, 1), float2(1, 0), float2(1, 0), float2(0, 1), float2(1, 1) };
	float2 corner = corners[vertex % 6u];
	float t = (vertex / 6u + corner.x) / float(SSPP_RIBBON_SUBDIVISIONS);
	float3 center = 0, tangent = float3(1, 0, 0), side = float3(0, 1, 0), normal;
	float4 appearance = Appearance[id], state = PositionAge[id], velocity = VelocityLifetime[id];
	output.RibbonStrand = start != end;
	output.AtlasIndex = min((uint)(appearance.z * 25), 24u);
	float3 viewRight = mul(FrameBuffer::CameraViewInverse[eye], float4(1, 0, 0, 0)).xyz;
	float3 viewUp = mul(FrameBuffer::CameraViewInverse[eye], float4(0, 1, 0, 0)).xyz;
	if (start == end) {
		output.AtlasIndex = PhysicalBloodRoundAtlasIndex;
		center = state.xyz - FrameBuffer::CameraPosAdjust[eye].xyz;
		side = viewUp;
		tangent = viewRight;
		center += ((corner.x * 2 - 1) * tangent + (corner.y * 2 - 1) * side) * appearance.x;
		output.UV = corner;
	} else {
		float3 b = state.xyz, c = PositionAge[id + 1u].xyz;
		float3 a = id > start ? PositionAge[id - 1u].xyz : 2 * b - c;
		float3 d = id + 1u < end ? PositionAge[id + 2u].xyz : 2 * c - b;
		BloodRibbonCurve(a, b, c, d, t, center, tangent);
		tangent = dot(tangent, tangent) > EPSILON_DIVISION_FINE ? normalize(tangent) : viewRight;
		center -= FrameBuffer::CameraPosAdjust[eye].xyz;
		float3 toCamera = -center * rsqrt(max(dot(center, center), EPSILON_DIVISION_FINE));
		side = cross(toCamera, tangent);
		if (dot(side, side) < EPSILON_LENGTH_SQ_DEGENERATE)
			side = viewUp - tangent * dot(viewUp, tangent);
		if (dot(side, side) < EPSILON_LENGTH_SQ_DEGENERATE)
			side = viewRight - tangent * dot(viewRight, tangent);
		side = normalize(side);
		float3 axis = PositionAge[end].xyz - PositionAge[start].xyz;
		float3 reference = cross(toCamera, axis);
		if (dot(reference, reference) < EPSILON_LENGTH_SQ_DEGENERATE)
			reference = viewUp;
		if (dot(side, reference) < 0)
			side = -side;
		float along = (id - start + t) / max(float(end - start), 1.0f);
		float taper = lerp(.08f, 1.0f, smoothstep(0, .08f, min(along, 1 - along)));
		appearance = lerp(appearance, Appearance[id + 1u], t);
		state = lerp(state, PositionAge[id + 1u], t);
		velocity = lerp(velocity, VelocityLifetime[id + 1u], t);
		float phase = appearance.w / 13.0f + appearance.z * 2 * Math::PI;
		float bulge = .5f + .5f * sin(phase);
		float width = lerp(.22f, 1.0f, bulge * bulge);
		center += side * (corner.y * 2 - 1) * appearance.x * taper * width;
		// appearance.w stores cumulative rest distance across broken links so UVs stay continuous.
		output.UV = float2(appearance.w / 128.0f + appearance.z, corner.y);
	}
	normal = normalize(cross(tangent, side));
	if (dot(normal, -center) < 0)
		normal = -normal;
	output.Position = mul(FrameBuffer::CameraViewProj[eye], float4(center, 1));
	output.WorldPosition = center;
	output.PreviousWorldPosition = center + FrameBuffer::CameraPosAdjust[eye].xyz -
	                               FrameBuffer::CameraPreviousPosAdjust[eye].xyz - velocity.xyz * min(max(DeltaTime, 0), max(state.w, 0));
	output.SurfaceNormal = normal;
	output.Tangent = tangent;
	output.Bitangent = side;
	output.AmbientVisibility = PhysicalBloodAmbient(center, normal);
	output.Life = saturate(1 - state.w / max(velocity.w, EPSILON_LIFETIME_COARSE));
	output.Opacity = appearance.y;
	output.Variation = appearance.z;
	Stereo::VR_OUTPUT stereo = SSPPStereoVSOutput(output.Position, eye);
	output.Position = stereo.VRPosition;
#if defined(VR)
	output.EyeIndex = eye;
	output.ClipDistance = stereo.ClipDistance;
	output.CullDistance = stereo.CullDistance;
#endif
	if (start == end && vertex >= 6u)
		output.Position = float4(2, 2, 2, 1);
	return output;
}
