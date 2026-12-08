#ifndef RR_REFLECTION_CAPTURE_HLSLI
#define RR_REFLECTION_CAPTURE_HLSLI
#include "Common/FrameBuffer.hlsli"
// The base capture excludes sky. Its raw radiance alpha and timestamp mark real geometry.
// Position is in the camera-relative frame of the last successful capture, scaled by 0.001.
float4 ReflectionCapture(TextureCube<float4> positions, TextureCube<float4> raw, SamplerState pointSampler,
	float3 captureDelta, float3 originMS, float3 direction, float roughness, float maxDistance)
{
	float3 R = normalize(direction);
	float3 origin = originMS - captureDelta;
	float3 query = R;
	float4 p = 0, color = 0;
	float t = 0, error = 0;
	[unroll] for (uint i = 0; i < 3; ++i)
	{
		p = positions.SampleLevel(pointSampler, query, 0);
		color = raw.SampleLevel(pointSampler, query, 0);
		float age = fmod(floor(fmod(SharedData::Timer, 64.0) * 16.0) / 16.0 - p.w + 64.0, 64.0);
		if (color.a < 0.9 || age >= 30 || !all(isfinite(p)) || !all(isfinite(color)))
			return 0;
		float3 hit = p.xyz * 1000.0;
		// Capture projects the negative direction behind the camera; its perspective division
		// lands on the forward cube direction. Verify reconstructed geometry, including aged texels.
		if (length(hit) < 16 || dot(normalize(hit), query) < 0.98)
			return 0;
		float3 v = hit - origin;
		t = dot(v, R);
		if (t <= 16 || t > maxDistance)
			return 0;
		error = length(v - R * t);
		float3 target = origin + R * t;
		if (dot(target, target) < 1)
			return 0;
		query = normalize(target);
	}
	uint w, h, levels;
	positions.GetDimensions(0, w, h, levels);
	float tolerance = max(16.0, length(p.xyz) * 1000.0 * 4.0 / max((float)w, 1.0) + t * roughness * roughness);
	float confidence = 0.65 * (1 - smoothstep(tolerance, tolerance * 2, error)) * (1 - smoothstep(0.25, 0.5, roughness));
	// Do not claim full visibility from sparse, camera-centred observations.
	return float4(max(color.rgb, 0) * confidence, confidence);
}
#endif
