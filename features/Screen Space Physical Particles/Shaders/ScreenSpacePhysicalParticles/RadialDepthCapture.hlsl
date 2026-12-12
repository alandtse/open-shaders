#include "Common/Math.hlsli"

cbuffer Capture : register(b0)
{
	float4 WorldRow0;
	float4 WorldRow1;
	float4 WorldRow2;
	float NearPlane;
	float FarPlane;
	float2 CapturePadding;
};

#if defined(VSHADER)
struct VS_INPUT
{
	float4 Position: POSITION0;
};

struct VS_OUTPUT
{
	float3 CaptureRelativePosition: TEXCOORD0;
};

VS_OUTPUT main(VS_INPUT input)
{
	VS_OUTPUT output;
	// Translation components already have RadialOrigin subtracted on the CPU to preserve float precision.
	output.CaptureRelativePosition = float3(
		dot(WorldRow0.xyz, input.Position.xyz) + WorldRow0.w,
		dot(WorldRow1.xyz, input.Position.xyz) + WorldRow1.w,
		dot(WorldRow2.xyz, input.Position.xyz) + WorldRow2.w);
	return output;
}
#endif

#if defined(GSHADER)
struct VS_OUTPUT
{
	float3 CaptureRelativePosition: TEXCOORD0;
};

struct GS_OUTPUT
{
	float4 Position: SV_POSITION;
	uint Face: SV_RenderTargetArrayIndex;
};

static const float3 FaceForward[6] = {
	float3(1.0f, 0.0f, 0.0f),
	float3(-1.0f, 0.0f, 0.0f),
	float3(0.0f, 1.0f, 0.0f),
	float3(0.0f, -1.0f, 0.0f),
	float3(0.0f, 0.0f, 1.0f),
	float3(0.0f, 0.0f, -1.0f)
};
static const float3 FaceRight[6] = {
	float3(0.0f, 0.0f, -1.0f),
	float3(0.0f, 0.0f, 1.0f),
	float3(1.0f, 0.0f, 0.0f),
	float3(1.0f, 0.0f, 0.0f),
	float3(1.0f, 0.0f, 0.0f),
	float3(-1.0f, 0.0f, 0.0f)
};
static const float3 FaceUp[6] = {
	float3(0.0f, 1.0f, 0.0f),
	float3(0.0f, 1.0f, 0.0f),
	float3(0.0f, 0.0f, -1.0f),
	float3(0.0f, 0.0f, 1.0f),
	float3(0.0f, 1.0f, 0.0f),
	float3(0.0f, 1.0f, 0.0f)
};

float4 ProjectToFace(float3 relative, uint face, float projectionQ)
{
	float forwardDistance = dot(relative, FaceForward[face]);
	return float4(
		dot(relative, FaceRight[face]),
		dot(relative, FaceUp[face]),
		forwardDistance * projectionQ - NearPlane * projectionQ,
		forwardDistance);
}

[maxvertexcount(18)] void main(triangle VS_OUTPUT input[3], inout TriangleStream<GS_OUTPUT> outputStream) {
	float projectionQ = FarPlane / max(FarPlane - NearPlane, EPSILON_DIVISION_COARSE);
	[unroll] for (uint face = 0u; face < 6u; ++face)
	{
		float4 clip0 = ProjectToFace(input[0].CaptureRelativePosition, face, projectionQ);
		float4 clip1 = ProjectToFace(input[1].CaptureRelativePosition, face, projectionQ);
		float4 clip2 = ProjectToFace(input[2].CaptureRelativePosition, face, projectionQ);

		bool outsideNear = clip0.z < 0.0f && clip1.z < 0.0f && clip2.z < 0.0f;
		bool outsideFar = clip0.z > clip0.w && clip1.z > clip1.w && clip2.z > clip2.w;
		bool outsideLeft = clip0.x < -clip0.w && clip1.x < -clip1.w && clip2.x < -clip2.w;
		bool outsideRight = clip0.x > clip0.w && clip1.x > clip1.w && clip2.x > clip2.w;
		bool outsideBottom = clip0.y < -clip0.w && clip1.y < -clip1.w && clip2.y < -clip2.w;
		bool outsideTop = clip0.y > clip0.w && clip1.y > clip1.w && clip2.y > clip2.w;
		if (outsideNear || outsideFar || outsideLeft || outsideRight || outsideBottom || outsideTop)
			continue;

		float4 clipPositions[3] = { clip0, clip1, clip2 };
		[unroll] for (uint vertex = 0u; vertex < 3u; ++vertex)
		{
			GS_OUTPUT output;
			output.Position = clipPositions[vertex];
			output.Face = face;
			outputStream.Append(output);
		}
		outputStream.RestartStrip();
	}
}
#endif

#if defined(CONVERTCS)
Texture2DArray<float> HardwareDepth : register(t0);
RWTexture2DArray<float> RadialDepth : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	uint width, height, layers;
	RadialDepth.GetDimensions(width, height, layers);
	if (dispatchID.x >= width || dispatchID.y >= height || dispatchID.z >= layers)
		return;

	float depth = HardwareDepth.Load(int4(dispatchID, 0));
	if (!isfinite(depth) || depth >= 0.9999999f) {
		RadialDepth[dispatchID] = 0.0f;
		return;
	}

	float denominator = FarPlane - depth * (FarPlane - NearPlane);
	float forwardDistance = NearPlane * FarPlane / max(denominator, EPSILON_DEPTH_RANGE_DIVISION);
	float2 facePosition =
		((float2(dispatchID.xy) + 0.5f) / float2(width, height)) * 2.0f - 1.0f;
	float radialDistance = forwardDistance * sqrt(1.0f + dot(facePosition, facePosition));
	RadialDepth[dispatchID] =
		isfinite(radialDistance) && radialDistance <= FarPlane ? radialDistance : 0.0f;
}
#endif
