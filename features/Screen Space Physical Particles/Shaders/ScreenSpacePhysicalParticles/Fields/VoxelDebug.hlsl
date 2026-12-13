#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"

cbuffer VoxelDebug : register(b0)
{
	float3 Origin;
	float CellSize;
	float3 FinerOrigin;
	float FinerExtent;
	float Opacity;
	float InverseMaxSpeed;
	uint Mode;
	uint Cascade;
	float2 ViewportSize;
	float FinerHeight;
	float DebugPadding;
};

struct VoxelPoint
{
	uint Index: TEXCOORD0;
	nointerpolation uint EyeIndex: TEXCOORD1;
};

#if defined(VSHADER)
VoxelPoint VSMain(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VoxelPoint output;
	uint localIndex;
	SSPPUnpackInstance(instanceID, localIndex, output.EyeIndex);
	output.Index = vertexID;
	return output;
}
#endif

struct CubeVertex
{
	float4 Position: SV_POSITION;
	float4 Color: COLOR0;
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;
	float CullDistance: SV_CullDistance0;
#endif
};

#if defined(GSHADER)
Texture3D<uint> Occupancy : register(t0);
Texture3D<float4> Velocity : register(t1);

void AppendVertex(float3 position, float4 color, uint eye, inout TriangleStream<CubeVertex> stream)
{
	Stereo::VR_OUTPUT stereo = SSPPStereoVSOutput(mul(FrameBuffer::CameraViewProj[eye], float4(position, 1.0f)), eye);
	CubeVertex output;
	output.Position = stereo.VRPosition;
	output.Color = color;
#	if defined(VR)
	output.ClipDistance = stereo.ClipDistance;
	output.CullDistance = stereo.CullDistance;
#	endif
	stream.Append(output);
}

void EmitArrow(float3 worldCenter, float3 direction, float strength, uint eye, inout TriangleStream<CubeVertex> stream)
{
	float3 reference = abs(direction.z) < 0.95f ? float3(0, 0, 1) : float3(0, 1, 0);
	float3 tangent = normalize(cross(reference, direction));
	float3 bitangent = cross(direction, tangent);
	float3 ring[3] = {
		tangent,
		-0.5f * tangent + 0.8660254f * bitangent,
		-0.5f * tangent - 0.8660254f * bitangent
	};
	// Both eyes size the arrow from eye 0, so they draw the same world geometry.
	float clipW = abs(mul(FrameBuffer::CameraViewProj[0], float4(worldCenter - FrameBuffer::CameraPosAdjust[0].xyz, 1.0f)).w);
	float worldPerPixel = 2.0f * clipW /
	                      max(ViewportSize.y * length(FrameBuffer::CameraViewProj[0][1].xyz), EPSILON_PROJECTION_DIVISION);
	float extent = max(CellSize * lerp(0.35f, 0.9f, strength), 8.0f * worldPerPixel);
	float3 center = worldCenter - FrameBuffer::CameraPosAdjust[eye].xyz;
	float3 tail = center - direction * (0.5f * extent);
	float3 tip = center + direction * (0.5f * extent);
	float3 neck = tip - direction * (0.34f * extent);
	float shaftRadius = max(0.045f * extent, 0.8f * worldPerPixel);
	float headRadius = max(0.18f * extent, 2.0f * worldPerPixel);
	float3 rgb = 0.5f + 0.5f * direction;
	rgb /= max(rgb.x, max(rgb.y, rgb.z));
	float4 color = float4(rgb, Opacity);
	[unroll] for (uint side = 0; side < 4; ++side)
	{
		float3 radial = ring[side % 3] * shaftRadius;
		AppendVertex(neck + radial, color, eye, stream);
		AppendVertex(tail + radial, color, eye, stream);
	}
	stream.RestartStrip();
	AppendVertex(tail + ring[0] * shaftRadius, color, eye, stream);
	AppendVertex(tail + ring[2] * shaftRadius, color, eye, stream);
	AppendVertex(tail + ring[1] * shaftRadius, color, eye, stream);
	stream.RestartStrip();
	[unroll] for (uint face = 0; face < 3; ++face)
	{
		AppendVertex(neck + ring[face] * headRadius, color, eye, stream);
		AppendVertex(neck + ring[(face + 1) % 3] * headRadius, color, eye, stream);
		AppendVertex(tip, color, eye, stream);
		stream.RestartStrip();
	}
	AppendVertex(neck + ring[0] * headRadius, color, eye, stream);
	AppendVertex(neck + ring[2] * headRadius, color, eye, stream);
	AppendVertex(neck + ring[1] * headRadius, color, eye, stream);
	stream.RestartStrip();
}

[maxvertexcount(24)] void GSMain(point VoxelPoint input[1], inout TriangleStream<CubeVertex> stream) {
	uint index = input[0].Index;
	uint eye = input[0].EyeIndex;
	uint width, height, depth;
	if (Mode == 0)
		Occupancy.GetDimensions(width, height, depth);
	else
		Velocity.GetDimensions(width, height, depth);
	uint3 cell = uint3(index % width, (index / width) % height, index / (width * height));
	float3 center = Origin + (float3(cell) + 0.5f) * CellSize;
	if (Cascade > 0 && all(center >= FinerOrigin) && all(center < FinerOrigin + float3(FinerExtent, FinerExtent, FinerHeight)))
		return;
	float4 color = 0.0f;
	if (Mode == 0) {
		if (Occupancy.Load(int4(cell, 0)) == 0)
			return;
		color = float4(Cascade == 0 ? float3(0.2f, 0.8f, 1.0f) :
									  (Cascade == 1 ? float3(0.4f, 1.0f, 0.35f) :
													  (Cascade == 2 ? float3(1.0f, 0.6f, 0.1f) : float3(0.8f, 0.35f, 1.0f))),
			Opacity);
	} else {
		float3 velocity = Velocity.Load(int4(cell, 0)).xyz;
		float magnitude = length(velocity);
		if (magnitude < 0.01f)
			return;
		// A runtime eye index passed into EmitArrow draws no arrows, so each eye gets a literal.
#	if defined(VR)
		[branch] if (eye != 0)
			EmitArrow(center, velocity / magnitude, sqrt(saturate(magnitude * InverseMaxSpeed)), 1, stream);
		else
#	endif
			EmitArrow(center, velocity / magnitude, sqrt(saturate(magnitude * InverseMaxSpeed)), 0, stream);
		return;
	}
	float3 relativeCenter = center - FrameBuffer::CameraPosAdjust[eye].xyz;
	float halfSize = CellSize * 0.46f;
	float3 corners[8];
	[unroll] for (uint corner = 0; corner < 8; ++corner)
		corners[corner] = relativeCenter + (float3(corner & 1u, (corner >> 1u) & 1u, corner >> 2u) * 2.0f - 1.0f) * halfSize;
	static const uint4 faces[6] = {
		uint4(0, 2, 1, 3), uint4(4, 5, 6, 7), uint4(0, 4, 2, 6),
		uint4(1, 3, 5, 7), uint4(0, 1, 4, 5), uint4(2, 6, 3, 7)
	};
	[unroll] for (uint face = 0; face < 6; ++face)
	{
		[unroll] for (uint vertex = 0; vertex < 4; ++vertex)
		{
			AppendVertex(corners[faces[face][vertex]], color, eye, stream);
		}
		stream.RestartStrip();
	}
}
#endif

#if defined(PSHADER)
float4 PSMain(CubeVertex input) :
	SV_TARGET
{
	return input.Color;
}
#endif
