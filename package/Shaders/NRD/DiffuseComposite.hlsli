#ifndef NRD_PORT_DIFFUSE_COMPOSITE_HLSLI
#define NRD_PORT_DIFFUSE_COMPOSITE_HLSLI
#include "NRD/NRDReblurSH.hlsli"

// Callers provide LoadSSGIPacked, DepthTexture, MasksTexture and AlbedoTexture.
// Coordinates are eye-local in the early pass and packed in the final pass.
bool NRDIsSkinMask(float2 mask) { return mask.x > 0.0 && mask.y < 1.5; }

float3 NRDSampleDiffuseIL(uint2 pixel, int2 minCoord, int2 maxCoord, bool raw)
{
	// Keep a single initialized return value and structured loop control for FXC.
	float3 il = 0.0;
	if (NRDIsSkinMask(MasksTexture[pixel].xy)) {
		const float centerDepth = SharedData::GetScreenDepth(DepthTexture[pixel]);
		float totalWeight = 0.0;
		[unroll] for (int y = -6; y <= 6; y += 3)
		{
			[unroll] for (int x = -6; x <= 6; x += 3)
			{
				const int2 tap = clamp(int2(pixel) + int2(x, y), minCoord, maxCoord);
				if (NRDIsSkinMask(MasksTexture[tap].xy)) {
					const float4 packed = LoadSSGIPacked(uint2(tap));
					// A zero hit distance marks an unwritten raw sample, not black light.
					if (!(raw && packed.w <= 0.0)) {
						const float difference = abs(SharedData::GetScreenDepth(DepthTexture[tap]) - centerDepth) / max(centerDepth * 0.01, 1.0);
						const float weight = exp2(-difference * difference);
						il += _NRD_YCoCgToLinear(packed.xyz) * weight;
						totalWeight += weight;
					}
				}
			}
		}
		il /= max(totalWeight, EPSILON_DIVISION);
	} else {
		il = _NRD_YCoCgToLinear(LoadSSGIPacked(pixel).xyz);
	}
	return il;
}

float3 NRDDiffuseContribution(uint2 pixel, int2 minCoord, int2 maxCoord, uint eyeMask, float saturation)
{
	const bool raw = (SharedData::ssgiSettings.RawDiffuse & eyeMask) != 0;
	if ((SharedData::ssgiSettings.EnableIL & eyeMask) == 0 ||
		(raw && LoadSSGIPacked(pixel).w <= 0.0))
		return 0.0;
	float3 il = NRDSampleDiffuseIL(pixel, minCoord, maxCoord, raw);
	il = max(lerp(Color::RGBToLuminance(il), il, saturation), 0.0);
	if ((SharedData::ssgiSettings.ReplaceAmbient & eyeMask) != 0)
		il *= 1.0 + clamp(MasksTexture[pixel].z, 0.0, 8.0);
	return il * Color::IrradianceToLinear(AlbedoTexture[pixel] / Color::PBRLightingScale);
}
#endif
