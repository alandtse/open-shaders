// Upsamples the half-resolution irradiance + AO to full resolution, depth-aware, for the deferred
// composite (RcTexture there): rgb irradiance / pi in linear units, AO in w.
// With DetailAO the AO is the full-resolution traced one, and the traced ambient keeps only its
// far share (ambient over cascade AO) before that AO is applied.

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "RadianceCascades/Common.hlsli"

Texture2D<float> FullDepth : register(t0);
Texture2D<float4> DepthNormal : register(t1);
Texture2D<float4> IrradianceAO : register(t2);
Texture2D<float4> NormalRoughness : register(t3);
Texture2D<float4> Moment : register(t4);
Texture2D<float4> Ambient : register(t5);
Texture2D<float> DetailAOTexture : register(t6);

RWTexture2D<float4> OutPacked : register(u0);
RWTexture2D<float4> OutAmbient : register(u1);  // rgb: visibility the composite applies to the game's ambient

static const float kMinCascadeAO = 0.05;

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= FullSize))
		return;

	float2 fullUV = (dtid.xy + 0.5) / (float2)FullSize;
	const float rawDepth = FullDepth[dtid.xy];
	float viewZ = SharedData::GetScreenDepth(rawDepth);
	if (abs(rawDepth - FrameBuffer::FarPlaneDepth()) <= 1e-6 || viewZ < kFirstPersonDepth) {
		OutPacked[dtid.xy] = float4(0, 0, 0, 1);
		if (AmbientAmount > 0)
			OutAmbient[dtid.xy] = 1;
		return;
	}
	const float3 N = normalize(GBuffer::DecodeNormal(NormalRoughness[dtid.xy].xy));
	const float3 P = float3((NDCToViewMul * fullUV + NDCToViewAdd) * viewZ, viewZ);

	float2 grid = fullUV * (float2)WorkSize - 0.5;
	int2 base = (int2)floor(grid);
	float2 f = grid - base;

	float4 acc = 0;
	float4 accMoment = 0;
	float3 accNormal = 0;
	float3 accAmbient = 0;
	const bool traceAmbient = AmbientAmount > 0;
	const bool detailAO = DetailAO != 0;
	float wsum = 0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		int2 p = clamp(base + int2(k & 1, k >> 1), 0, (int2)WorkSize - 1);
		float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
		const float4 dn = DepthNormal[p];
		const float facing = saturate(dot(dn.yzw, N));
		// Distance from the work pixel's plane rather than depth: ground seen at a grazing angle changes
		// depth quickly from pixel to pixel, and a depth test would keep only the nearest tap.
		const float planeDistance = abs(dot(WorkToViewPosition(p + 0.5, dn.x) - P, dn.yzw));
		w *= (exp(-planeDistance / max(viewZ * 0.02, 1.0)) + 1e-4) * (facing * facing + 0.02);
		const float4 irradianceAO = IrradianceAO[p];
		acc += w * irradianceAO;
		accMoment += w * Moment[p];
		accNormal += w * dn.yzw;
		[branch] if (traceAmbient)
			accAmbient += w * Ambient[p].rgb / (detailAO ? max(saturate(irradianceAO.a), kMinCascadeAO) : 1.0);
		wsum += w;
	}
	acc /= max(wsum, 1e-7);

	// The cascades gathered around the geometric normal; rescale to this pixel's own normal from the direction of the arriving light.
	const float3 momentVS = FrameBuffer::WorldToView(accMoment.xyz, false);
	const float3 gatherNormal = normalize(accNormal);
	const float2 gathered = dot(momentVS, gatherNormal) + float2(0.0, 0.5 * accMoment.w);
	if (gathered.x > 1e-6 * wsum) {
		const float2 gain = (dot(momentVS, N) + float2(0.0, 0.5 * accMoment.w)) / gathered;
		const float alignment = saturate(dot(N, gatherNormal));
		acc.rgb *= clamp(lerp(gain.y, gain.x, alignment * alignment), 0.0, 2.0);
	}

	float visibility = saturate(acc.a);
	[branch] if (detailAO)
		visibility = DetailAOTexture[dtid.xy];
	const float ao = pow(max(visibility, 1e-4), AOPower);
	OutPacked[dtid.xy] = float4(max(acc.rgb, 0), ao);

	[branch] if (traceAmbient)
	{
		float3 traced = saturate(accAmbient / max(wsum, 1e-7));
		if (detailAO)
			traced *= visibility;
		const float luminance = max(dot(traced, float3(0.2126, 0.7152, 0.0722)), 1e-4);
		traced *= pow(luminance, AOPower) / luminance;
		OutAmbient[dtid.xy] = float4(lerp(ao, traced, AmbientAmount), 1);
	}
}
