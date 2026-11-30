#ifndef POST_PROCESSING_CONVERT_COLOR_HLSLI
#define POST_PROCESSING_CONVERT_COLOR_HLSLI

#include "Common/Color.hlsli"

static const uint GamutACEScg = 1;
static const uint GamutRec2020 = 2;

float4 ConvertColor(float4 color, uint inputGamut, uint outputGamut, float gamma, float scale)
{
	color.rgb *= scale;
	if (inputGamut != outputGamut) {
		if (inputGamut == GamutACEScg)
			color.rgb = AP1TosRGB(color.rgb);
		else if (inputGamut == GamutRec2020)
			color.rgb = mul(XYZ_2_sRGB_MAT, mul(Rec2020_2_XYZ_MAT, color.rgb));
		if (outputGamut == GamutACEScg)
			color.rgb = sRGBToAP1(color.rgb);
		else if (outputGamut == GamutRec2020)
			color.rgb = mul(XYZ_2_Rec2020_MAT, mul(sRGB_2_XYZ_MAT, color.rgb));
	}
	if (gamma != 1.0)
		color.rgb = Color::SignedPow(color.rgb, gamma);
	return color;
}

#endif
