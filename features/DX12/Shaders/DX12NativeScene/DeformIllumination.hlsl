#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/WindConstants.hlsli"
#if defined(ILLUMINATION_GRASS)
#	include "Common/GrassWindResponse.hlsli"
#	include "Common/WaterHeight.hlsli"
#	if defined(GRASS_COLLISION)
#		include "GrassCollision/GrassCollisionBend.hlsli"
#	endif
#else
#	include "Common/TreeWind.hlsli"
#	if defined(TREE_WIND)
#		include "TreeWind/TreeWind.hlsli"
#	endif
#endif

struct Placement
{
	row_major float3x4 transform;
	uint4 identifier;
	float3 root;
	uint kind;
	float3 tip;
	float weight;
	float4 response;
};

StructuredBuffer<Placement> Rest : register(t0);
RWTexture2D<uint4> Descriptors : register(u0);

cbuffer Update : register(b0)
{
	uint First;
	uint Count;
	uint EnableTrunk;
	uint Storm;
	float Time;
	float StormTime;
	float Intensity;
	float StormWrap;
}

#if defined(ILLUMINATION_GRASS)
float3 Displacement(Placement mesh, float3 root, float3 tip)
{
	const float3 eyeRoot = root - FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 blade = tip - root;
	const float timer = Time * mesh.response.x;
	const float storm = StormTime * mesh.response.x;
	const float phase = storm - floor(storm / StormWrap + 0.5) * StormWrap;
	float4 response, previous;
	float2 flutter;
	GrassWindResponse::SampleWithStormTimers(root.xy - mesh.root.xy, root.xy, root.xy,
		Math::IdentityMatrix, Math::IdentityMatrix, timer, timer, phase.xx, Storm != 0u,
		WaterHeight::IsBelowSurface(eyeRoot), response, previous, flutter);
	float3 axis;
	float angle;
	float3 offset = GrassWind::ApplyResponse(mesh.weight, mesh.weight, float3(mesh.response.yz, Intensity),
		blade.z, 0.0, length(blade), response, flutter.x, axis, angle);
#	if defined(GRASS_COLLISION)
	const float4 field = GrassCollision::SampleCurrentDeformation(eyeRoot.xy);
	const float fade = smoothstep(GrassCollision::FADE_DISTANCE, 0.0, length(eyeRoot));
	offset += GrassCollision::CalculateDisplacement(blade + offset, 0.0.xxx, field, mesh.weight * mesh.weight,
		GrassCollision::LimitCompressionHeight(GrassCollision::CompressionWeight(mesh.weight), mesh.weight, length(blade)),
		fade, Math::IdentityMatrix, axis, angle);
#	endif
	return offset;
}
#else
static const uint kBillboard = 1u;
static const uint kTrunk = 2u;

float3 Displacement(Placement mesh, float3 root, float3 tip)
{
	float3 offset = 0.0.xxx;
#	if defined(TREE_WIND)
	if (mesh.kind == kBillboard && TreeLodWind::IsEnabled()) {
		const float3 foot = (root - mesh.root) / mesh.response.w;
		const float distance = length(tip - FrameBuffer::CameraPosAdjust[0].xyz);
		const float scale = length(tip - root) / (mesh.tip.z * mesh.response.w);
		offset = float3(TreeLodWind::GetBillboardOffset(foot, mesh.tip.z, scale, distance, TreeLodWind::Wind.x) * mesh.response.w, 0);
	}
#	endif
	if (mesh.kind == kTrunk && EnableTrunk != 0u) {
		float2 velocity = TreeWindSpring::SampleCurrent(root.xy);
		[branch] if (TreeWindSpring::TransientHistoryMask != 0u)
		{
			WindField::TransientImpulseSample impulse = TreeWind::Detail::ResolveTransientSample(
				length(tip - root), TreeWind::Detail::SampleCurrentTransientAt(root),
				TreeWind::Detail::SampleCurrentTransientAt((root + tip) * 0.5),
				TreeWind::Detail::SampleCurrentTransientAt(tip));
			velocity += TreeWind::Detail::LimitTrunkTransientVelocity(
				impulse.velocity * max(mesh.response.z, 0.0), mesh.weight, mesh.response.w)
			                .xy;
		}
		float3x3 normals;
		offset = TreeWind::BendDisplacement(tip, tip, velocity, root, tip - root, length(tip - root),
			mesh.response.y, mesh.response.x, mesh.weight, normals);
	}
	return offset;
}
#endif

static const uint kRow = 64;
static const uint kDescriptorWords = 4;
static const float kMinimumRelativeVolume = 0.01;

[numthreads(kRow, 1, 1)] void main(uint id : SV_DispatchThreadID) {
	if (id >= Count)
		return;
	Placement mesh = Rest[id];
	float3 base = 0.0.xxx;
#if !defined(ILLUMINATION_GRASS)
	if (mesh.kind == kTrunk)
		base = mesh.root;
#endif
	float3 root = mul(mesh.transform, float4(base, 1));
	float3 tip = mul(mesh.transform, float4(mesh.tip, 1));
	float3 offset = Displacement(mesh, root, tip);
	float3 axis = mesh.tip - base;
	float3 slope = axis / max(dot(axis, axis), EPSILON_WIND_LENGTH_SQ);
	float4 weight = float4(slope, -dot(slope, base));
	row_major float3x4 delta = float3x4(weight * offset.x, weight * offset.y, weight * offset.z);
	// Full compression must not make an instance transform singular.
	float volume = determinant((float3x3)(mesh.transform + delta)) / determinant((float3x3)mesh.transform);
	if (all(isfinite(offset)) && isfinite(volume)) {
		float fraction = (1.0 - kMinimumRelativeVolume) / max(1.0 - volume, 1.0 - kMinimumRelativeVolume);
		mesh.transform += delta * fraction;
	}
	uint index = First + id;
	uint2 p = uint2((index % kRow) * kDescriptorWords, index / kRow);
	Descriptors[p] = asuint(mesh.transform[0]);
	Descriptors[p + uint2(1, 0)] = asuint(mesh.transform[1]);
	Descriptors[p + uint2(2, 0)] = asuint(mesh.transform[2]);
	Descriptors[p + uint2(3, 0)] = mesh.identifier;
}
