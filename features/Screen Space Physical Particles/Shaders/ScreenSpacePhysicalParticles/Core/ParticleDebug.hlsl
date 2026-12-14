#include "Common/FrameBuffer.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"
#include "ScreenSpacePhysicalParticles/ProceduralQuad.hlsli"

StructuredBuffer<float4> PositionAge : register(t0);
StructuredBuffer<float4> Appearance : register(t2);
StructuredBuffer<uint> RenderIndices : register(t5);

struct DebugVertexOutput
{
	float4 Position: SV_POSITION;
	float Opacity: TEXCOORD0;
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;
	float CullDistance: SV_CullDistance0;
	nointerpolation uint EyeIndex: TEXCOORD1;
#endif
};

#if defined(VSHADER)
DebugVertexOutput VSMain(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	uint localIndex, eye;
	SSPPUnpackInstance(instanceID, localIndex, eye);
	uint particleID = RenderIndices[localIndex];
	float4 positionAge = PositionAge[particleID];
	float4 appearance = Appearance[particleID];
	float2 corner = GetProceduralQuadCorner(vertexID);

	float3 viewRight = mul(
		FrameBuffer::CameraViewInverse[eye],
		float4(1.0f, 0.0f, 0.0f, 0.0f))
	                       .xyz;
	float3 viewUp = mul(
		FrameBuffer::CameraViewInverse[eye],
		float4(0.0f, 1.0f, 0.0f, 0.0f))
	                    .xyz;
	float3 cameraRelative = positionAge.xyz - FrameBuffer::CameraPosAdjust[eye].xyz;
	float radius = max(appearance.x, 0.0f);
	float3 vertexPosition = cameraRelative +
	                        viewRight * corner.x * radius +
	                        viewUp * corner.y * radius;

	DebugVertexOutput output;
	output.Position = mul(
		FrameBuffer::CameraViewProj[eye],
		float4(vertexPosition, 1.0f));
	output.Opacity = saturate(appearance.y);
	Stereo::VR_OUTPUT stereo = SSPPStereoVSOutput(output.Position, eye);
	output.Position = stereo.VRPosition;
#	if defined(VR)
	output.EyeIndex = eye;
	output.ClipDistance = stereo.ClipDistance;
	output.CullDistance = stereo.CullDistance;
#	endif
	return output;
}
#endif

float4 PSMain(DebugVertexOutput input) : SV_TARGET
{
	return float4(1.0f, 1.0f, 1.0f, input.Opacity);
}
