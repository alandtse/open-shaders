#include "Common/IlluminationFire.hlsli"
#include "Common/SharedData.hlsli"

struct FireVertex
{
	float4 Position: SV_Position;
	float2 Ndc: TEXCOORD0;
	nointerpolation float4 BaseHeight: TEXCOORD1;
	nointerpolation float4 TintCandle: TEXCOORD2;
};

float2 FireWind()
{
	return SharedData::InInterior ? 0.0f : clamp(SharedData::WindFieldAmbient.xy, -1.0f, 1.0f);
}

#if defined(VSHADER)
#	include "Common/IlluminationFireSource.hlsli"

cbuffer FireBatch : register(b0)
{
	FireSource Sources[kFireCapacity];
};

FireVertex main(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
	const FireSource source = Sources[instance];
	const float3 base = source.baseHeight.xyz - FrameBuffer::CameraPosAdjust[0].xyz;
	const bool candle = source.tintCandle.w < 0;
	const float2 lean = IlluminationFire::Lean(FireWind(), candle);
	const float radius = IlluminationFire::Radius(candle);

	float2 lo = 1.0f;
	float2 hi = -1.0f;
	bool behind = false, inFront = false;
	[unroll] for (uint i = 0; i < 8; ++i)
	{
		const float z = (i & 4) ? IlluminationFire::kTop : IlluminationFire::kBottom;
		const float2 offset = float2((i & 1) ? radius : -radius, (i & 2) ? radius : -radius);
		const float3 corner = base + source.baseHeight.w * float3(offset + z * lean, z);
		const float4 clip = mul(FrameBuffer::CameraViewProj[0], float4(corner, 1));
		const float2 ndc = clip.xy / max(clip.w, EPSILON_PROJECTION_DIVISION);
		lo = min(lo, ndc);
		hi = max(hi, ndc);
		behind = behind || clip.w <= EPSILON_PROJECTION_DIVISION;
		inFront = inFront || clip.w > EPSILON_PROJECTION_DIVISION;
	}

	// A volume that straddles the camera plane can project past any of its visible corners.
	if (behind) {
		lo = -1.0f;
		hi = inFront ? 1.0f : -1.0f;
	}
	const uint indices[6] = { 0, 1, 2, 2, 1, 3 };
	const uint index = indices[vertex];
	FireVertex output;
	output.Ndc = clamp(float2((index & 1) ? hi.x : lo.x, (index & 2) ? hi.y : lo.y), -1.0f, 1.0f);
	output.Position = float4(output.Ndc, 0.0f, 1.0f);
	output.BaseHeight = source.baseHeight;
	output.TintCandle = source.tintCandle;
	return output;
}
#elif defined(PSHADER)
#	include "Common/FireSettings.hlsli"
#	include "Common/PreExposure.hlsli"

float4 main(FireVertex input) : SV_Target0
{
	const float depth = SharedData::DepthTexture.Load(int3(input.Position.xy, 0)).x;
	const bool hit = depth != FrameBuffer::FarPlaneDepth() && depth >= 0.0f && depth <= 1.0f;
	const float4 projected = mul(FrameBuffer::CameraViewProjInverse[0], float4(input.Ndc, hit ? depth : 0.5f, 1));
	if (abs(projected.w) <= EPSILON_DIVISION_FINE)
		discard;
	const float3 eye = mul(FrameBuffer::CameraViewInverse[0], float4(0, 0, 0, 1)).xyz;
	const float3 ray = projected.xyz / projected.w - eye;
	const float distanceToHit = length(ray);
	const float3 direction = ray / max(distanceToHit, EPSILON_DIVISION);
	float rain = 0.0f;
#	if defined(WETNESS_EFFECTS)
	if (!SharedData::InInterior && SharedData::wetnessEffectsSettings.EnableWetnessEffects)
		rain = saturate(SharedData::wetnessEffectsSettings.Raining);
#	endif
	const float4 fire = IlluminationFire::Trace(eye + FrameBuffer::CameraPosAdjust[0].xyz, direction, hit ? distanceToHit : DEPTH_SKY_SENTINEL,
		input.BaseHeight.xyz, input.BaseHeight.w, SharedData::Timer, FireWind(), rain, input.TintCandle.w < 0);
	if (fire.a <= EPSILON_DIVISION)
		discard;
	const float3 color = ApplyAdditiveCurves(input.TintCandle.rgb * fire.rgb / max(fire.a, EPSILON_DIVISION), true, false);
	const float opacity = fire.a * abs(input.TintCandle.w);
	return float4(PreExposure::EncodeScene(color) * opacity, opacity);
}
#endif
