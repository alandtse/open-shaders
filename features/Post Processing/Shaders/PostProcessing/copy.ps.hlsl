#include "Common/VR.hlsli"
#include "PostProcessing/ConvertColor.hlsli"
#include "PostProcessing/fullscreen.hlsli"

Texture2D<float4> texSrc : register(t0);
SamplerState linearSampler : register(s0);
cbuffer CopyConstants : register(b1)
{
	uint inputGamut;
	uint outputGamut;
	float gamma;
	uint resample;
	float scale;
};

float4 main(FullscreenTriangleVSOutput input) : SV_Target
{
	float4 color;
	if (resample) {
		uint2 dimensions;
		texSrc.GetDimensions(dimensions.x, dimensions.y);
		float2 uv = Stereo::ClampToEyeUV(input.TexCoord, Stereo::GetEyeIndexFromTexCoord(input.TexCoord), dimensions);
		color = texSrc.SampleLevel(linearSampler, uv, 0);
	} else {
		color = texSrc.Load(int3(input.Position.xy, 0));
	}
	return ConvertColor(color, inputGamut, outputGamut, gamma, scale);
}
