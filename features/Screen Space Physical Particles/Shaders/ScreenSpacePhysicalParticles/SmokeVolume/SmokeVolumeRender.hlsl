#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"
#include "ScreenSpacePhysicalParticles/SmokeVolume/SmokeVolume.hlsli"

struct VertexOutput
{
	float4 Position: SV_POSITION;
	float3 RelativePosition: TEXCOORD0;
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;
	float CullDistance: SV_CullDistance0;
	nointerpolation uint EyeIndex: TEXCOORD1;
#endif
};

#if defined(VSHADER)
// Corner bits are x, y, z; each face is clockwise seen from outside.
static const uint SMOKE_BOX_CORNERS[36] = {
	4, 6, 7, 4, 7, 5,
	0, 1, 3, 0, 3, 2,
	1, 5, 7, 1, 7, 3,
	2, 6, 4, 2, 4, 0,
	3, 7, 6, 3, 6, 2,
	0, 4, 5, 0, 5, 1
};

VertexOutput VSMain(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VertexOutput output = (VertexOutput)0;
	uint localIndex, eye;
	SSPPUnpackInstance(instanceID, localIndex, eye);
	const uint corner = SMOKE_BOX_CORNERS[vertexID];
	const float3 local = lerp(BoxMin, BoxMax, float3(corner & 1u, (corner >> 1) & 1u, (corner >> 2) & 1u));
	output.RelativePosition = local + (VolumeOrigin - FrameBuffer::CameraPosAdjust[eye].xyz);
	const Stereo::VR_OUTPUT stereo = SSPPStereoVSOutput(mul(FrameBuffer::CameraViewProj[eye], float4(output.RelativePosition, 1)), eye);
	output.Position = stereo.VRPosition;
#	if defined(VR)
	output.EyeIndex = eye;
	output.ClipDistance = stereo.ClipDistance;
	output.CullDistance = stereo.CullDistance;
#	endif
	return output;
}
#endif

#if defined(PSHADER)
#	include "Common/ColorManagement.hlsli"
#	include "Common/Random.hlsli"
#	include "Common/VR.hlsli"
#	include "ScreenSpacePhysicalParticles/ColorCompat.hlsli"
#	include "ScreenSpacePhysicalParticles/SceneFog.hlsli"

Texture3D<float4> SmokeLighting : register(t0);
Texture2D<float> SceneDepth : register(t2);
SamplerState LinearSampler : register(s0);

static const float SMOKE_OPAQUE_TRANSMITTANCE = 0.01f;
// Distance between samples in voxels.
static const float SMOKE_STEP_VOXELS = 1.5f;

// Premultiplied: the volume is composited over the scene once per eye.
float4 PSMain(VertexOutput input) :
	SV_TARGET
{
	uint eye = 0u;
#	if defined(VR)
	eye = input.EyeIndex;
#	endif
	const float3 eyeOffset = FrameBuffer::ViewToWorld(0.0f.xxx, true, eye);
	const float3 direction = normalize(input.RelativePosition - eyeOffset);
	const float3 origin = FrameBuffer::CameraPosAdjust[eye].xyz + eyeOffset - VolumeOrigin;
	float2 interval = SmokeVolume::BoxInterval(origin, direction, BoxMin, BoxMax);
	const float viewDepthPerUnit = mul(FrameBuffer::CameraView[eye], float4(direction, 0)).z;
	const float sceneDepth = SharedData::GetScreenDepth(SceneDepth.Load(int3(input.Position.xy, 0)));
	interval.y = min(interval.y, sceneDepth / max(viewDepthPerUnit, EPSILON_DIVISION));
	const float travel = interval.y - interval.x;
	clip(travel);

	const uint stepCount = clamp((uint)ceil(travel * length(direction / VoxelSize) / SMOKE_STEP_VOXELS), 1u, StepLimit);
	const float stepLength = travel / stepCount;
	const float noise = Random::InterleavedGradientNoise(Stereo::EyeStableNoiseCoord(input.Position.xy, SharedData::BufferDim.xy), SharedData::FrameCount);
	const float jitter = lerp(0.5f, noise, Jitter);
	const float3 toTexture = rcp(GridSize * VoxelSize);
	float eyeDistance = interval.x + jitter * stepLength;
	float3 position = (origin + direction * eyeDistance) * toTexture;
	const float3 stride = direction * stepLength * toTexture;

	float3 light = 0.0f;
	float transmittance = 1.0f;
	[loop] for (uint step = 0; step < stepCount && transmittance > SMOKE_OPAQUE_TRANSMITTANCE; ++step, position += stride, eyeDistance += stepLength)
	{
		const float4 smoke = SmokeLighting.SampleLevel(LinearSampler, position, 0);
		const float absorbed = 1.0f - exp(-smoke.a * SmokeVolume::NearFade(eyeDistance, NearFadeDistance) * stepLength);
		light += transmittance * smoke.rgb * (absorbed / max(smoke.a, EPSILON_DIVISION));
		transmittance *= 1.0f - absorbed;
	}

	const float alpha = 1.0f - transmittance;
	clip(alpha - EPSILON_VISIBLE_ALPHA);
	float3 color = light / alpha;
	const float viewDistance = 0.5f * (interval.x + interval.y);
	color = SSPPSceneFog::Apply(color, SSPPSceneFog::Amount(viewDistance, FogParameters), FogNearColor.rgb, FogFarColor.rgb);
	return float4(SSPPColor::ToSceneTarget(color, SceneGammaTarget) * alpha, alpha);
}
#endif
