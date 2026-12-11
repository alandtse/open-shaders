#include "/Shaders/Common/FrameBuffer.hlsli"
#include "/Shaders/Common/ReverseZ.hlsli"
#include "/Shaders/GPUParticles/Common.hlsli"

/// One instance row's look over life; mirrored by GPUParticles::InstanceLook in C++ (96 bytes).
struct InstanceLook
{
	float4 size;
	float4 color[4];
	float softness;
	uint additive;
	float2 pad;
};

StructuredBuffer<ParticleData> Particles : register(t0);
StructuredBuffer<InstanceSimData> Instances : register(t1);
StructuredBuffer<ActiveSlabChunk> Chunks : register(t2);
StructuredBuffer<InstanceLook> Looks : register(t3);
Texture2D<float> SceneDepth : register(t4);

cbuffer DrawCB : register(b0)
{
	uint AdditivePass;
	uint EyeIndex;
	uint2 Pad0;
};

struct VSOutput
{
	float4 position: SV_POSITION;
	float4 color: COLOR0;
	float2 corner: TEXCOORD0;
	nointerpolation float softness: TEXCOORD1;
};

float Curve4(float4 keys, float age)
{
	const float t = saturate(age) * 3.0;
	const uint index = min((uint)t, 2u);
	return lerp(keys[index], keys[index + 1u], t - index);
}

float4 ColorAt(InstanceLook look, float age)
{
	const float t = saturate(age) * 3.0;
	const uint index = min((uint)t, 2u);
	return lerp(look.color[index], look.color[index + 1u], t - index);
}

VSOutput VSMain(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VSOutput output = (VSOutput)0;
	output.position = float4(2.0, 2.0, 2.0, 1.0);
	const ActiveSlabChunk chunk = Chunks[instanceID / 64u];
	const uint slot = chunk.chunkBase + instanceID % 64u;
	const InstanceSimData instance = Instances[chunk.instanceSlot];
	const InstanceLook look = Looks[chunk.instanceSlot];
	if (slot - instance.slotParams.x >= instance.slotParams.y || look.additive != AdditivePass)
		return output;
	const ParticleData particle = Particles[slot];
	if (!(particle.maxLife > 0.0))
		return output;

	const float age = particle.life / particle.maxLife;
	const float2 corner = float2(vertexID & 1u ? 1.0 : -1.0, vertexID & 2u ? -1.0 : 1.0);
	const float halfSize = 0.5 * Curve4(look.size, age) * particle.size;
	const float3 right = FrameBuffer::CameraView[EyeIndex][0].xyz;
	const float3 up = FrameBuffer::CameraView[EyeIndex][1].xyz;
	const float3 positionCS = particle.position - FrameBuffer::CameraPosAdjust[EyeIndex].xyz + (right * corner.x + up * corner.y) * halfSize;
	output.position = mul(FrameBuffer::CameraViewProj[EyeIndex], float4(positionCS, 1.0));
	output.color = ColorAt(look, age) * float4(particle.color, 1.0);
	output.corner = corner;
	output.softness = look.softness;
	return output;
}

/// Distance from the eye along the view axis for a post-projection depth; works for forward and reverse Z.
float ViewDistance(float depth)
{
	const float4 view = mul(FrameBuffer::CameraProjInverse[EyeIndex], float4(0.0, 0.0, depth, 1.0));
	return abs(view.z / view.w);
}

float4 PSMain(VSOutput input) : SV_Target
{
	const float sceneDepth = SceneDepth.Load(int3(input.position.xy, 0));
	if (sceneDepth != input.position.z && FrameBuffer::NearerDepth(sceneDepth, input.position.z) == sceneDepth)
		discard;
	// Soft particles: fade out over Softness world units in front of the scene, so the billboard
	// does not cut a hard line where it meets geometry. Softness 0 keeps the hard edge.
	float depthFade = 1.0;
	if (input.softness > 0.0)
		depthFade = saturate((ViewDistance(sceneDepth) - ViewDistance(input.position.z)) / input.softness);
	const float falloff = pow(saturate(1.0 - dot(input.corner, input.corner)), 1.5);
	const float alpha = input.color.a * falloff * depthFade;
	return AdditivePass != 0u ? float4(input.color.rgb * alpha, 0.0) : float4(input.color.rgb, alpha);
}
