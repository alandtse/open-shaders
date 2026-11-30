#ifndef COMMON_PRE_EXPOSURE_HLSLI
#define COMMON_PRE_EXPOSURE_HLSLI

// World radiance stays gamma encoded until SceneGammaDecodeCS, so a real scale here would corrupt it.
namespace PreExposure
{
	static const float Scale = 1.0;
	static const float InverseScale = 1.0;
	static const float HistoryScale = 1.0;
	float Encode(float value) { return value * Scale; }
	float3 Encode(float3 value) { return value * Scale; }
	float Decode(float value) { return value * InverseScale; }
	float3 Decode(float3 value) { return value * InverseScale; }
	float3 History(float3 value) { return value * HistoryScale; }
	float3 EncodeScene(float3 value) { return value; }
}

#endif
