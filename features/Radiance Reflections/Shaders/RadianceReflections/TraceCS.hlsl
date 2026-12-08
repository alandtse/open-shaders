// One GGX visible-normal ray per work pixel (mirror below kMirrorRoughness) through the closest-depth pyramid.

#include "Common/Random.hlsli"
#include "RadianceReflections/Common.hlsli"

Texture2D<float> Depth : register(t0);
Texture2D<float4> NormalRough : register(t1);
Texture2D<float> HiZ : register(t2);

RWTexture2D<float4> OutRay : register(u0);      // front hit: view-space hit position; otherwise the ray direction. w: pdf, 0 untraced
RWTexture2D<float2> OutRayInfo : register(u1);  // x: confidence of a front hit, y: share of the fallback a back hit leaves visible

static const float kFloatMax = 3.402823466e+38;
static const float kMirrorPdf = 1e30;
static const uint kGf4Double[4] = { 0, 2, 3, 1 };

// 2x2 pixels x 4 frames cover a 4x4 grid of strata exactly once (two orthogonal latin squares over GF(4)), period 4.
float2 LobeSample(uint2 pixel, uint frame)
{
	const uint a = (pixel.x & 1) | ((pixel.y & 1) << 1);
	const uint b = frame & 3;
	const uint2 stratum = uint2(a ^ b, a ^ kGf4Double[b]);
	const uint3 h = Random::pcg3d(uint3(pixel, 0x52525252u));
	const uint3 block = Random::pcg3d(uint3(pixel >> 1, 0x13579bdfu));
	const float2 jitter = (h.xy >> 16) / 65536.0;
	const float2 rotation = (block.xy >> 16) / 65536.0;
	return frac((stratum + jitter) * 0.25 + rotation);
}

float3 SampleVndf(float3 Ve, float alpha, float2 u)
{
	const float3 Vh = normalize(float3(alpha * Ve.xy, Ve.z));
	const float lensq = dot(Vh.xy, Vh.xy);
	const float3 T1 = lensq > 0 ? float3(-Vh.y, Vh.x, 0) * rsqrt(lensq) : float3(1, 0, 0);
	const float3 T2 = cross(Vh, T1);
	const float r = sqrt(u.x);
	const float phi = 2.0 * Math::PI * u.y;
	const float t1 = r * cos(phi);
	const float s = 0.5 * (1.0 + Vh.z);
	const float t2 = (1.0 - s) * sqrt(1.0 - t1 * t1) + s * r * sin(phi);
	const float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0, 1.0 - t1 * t1 - t2 * t2)) * Vh;
	return normalize(float3(alpha * Nh.xy, max(0.0, Nh.z)));
}

float3 HiZMarch(float3 origin, float3 direction, out bool validHit)
{
	const float3 invDir = abs(direction) > 1e-12 ? 1.0 / direction : 0.0;
	const float2 floorOffset = direction.xy < 0 ? 0.0 : 1.0;
	const float2 uvOffset = (direction.xy < 0 ? -0.005 : 0.005) * RcpWorkSize;

	int mip = 0;
	float2 mipRes = (float2)WorkSize;
	float2 rcpMipRes = RcpWorkSize;
	const float2 start = ((floor(mipRes * origin.xy) + floorOffset) * rcpMipRes + uvOffset) * invDir.xy - origin.xy * invDir.xy;
	float t = min(abs(direction.x) > 1e-12 ? start.x : kFloatMax, abs(direction.y) > 1e-12 ? start.y : kFloatMax);
	validHit = false;
	if (t == kFloatMax || t < 0 || any(origin.xy < 0) || any(origin.xy >= 1))
		return origin;
	float3 position = origin + t * direction;

	uint iterations = 0;
	[loop] while (iterations < StepCount && mip >= 0)
	{
		if (t > 1.0 || any(position.xy < 0.0) || any(position.xy >= 1.0) || position.z > 1.0 - 1e-6)
			break;
		const float2 mipPosition = mipRes * position.xy;
		const float surfaceZ = HiZ.Load(int3((int2)mipPosition, mip));
		const float2 plane = (floor(mipPosition) + floorOffset) * rcpMipRes + uvOffset;
		float3 boundary = float3(plane, surfaceZ) * invDir - origin * invDir;
		boundary.xy = abs(direction.xy) > 1e-12 ? boundary.xy : kFloatMax;
		boundary.z = direction.z > 1e-12 ? boundary.z : kFloatMax;
		const float tMin = min(min(boundary.x, boundary.y), boundary.z);
		const bool above = surfaceZ > position.z;
		const bool skipped = asuint(tMin) != asuint(boundary.z) && above;
		if (above && tMin == kFloatMax)
			break;
		t = above ? tMin : t;
		position = origin + t * direction;
		if (!(skipped && mip >= (int)kHiZMips - 1)) {
			mip += skipped ? 1 : -1;
			mipRes *= skipped ? 0.5 : 2.0;
			rcpMipRes *= skipped ? 2.0 : 0.5;
		}
		++iterations;
	}
	validHit = t <= 1.0 && mip < 0 && all(position.xy >= 0.0) && all(position.xy < 1.0) && position.z >= 0.0 && position.z < 1.0 - 1e-6;
	return position;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	const float viewZ = Depth[dtid.xy];
	const float4 nr = NormalRough[dtid.xy];
	const float roughness = nr.w;
	if (roughness >= RoughnessCutoff || viewZ <= 0 || dot(nr.xyz, nr.xyz) < 0.25 || viewZ >= SharedData::GetScreenDepth(FrameBuffer::FarPlaneDepth()) * 0.999) {
		OutRay[dtid.xy] = 0;
		OutRayInfo[dtid.xy] = float2(0, 1);
		return;
	}

	const float2 uv = (dtid.xy + 0.5) * RcpWorkSize;
	const float3 P = UVToViewPosition(uv, viewZ);
	const float3 N = nr.xyz;
	const float3 V = -normalize(P);
	const float NdotV = max(dot(N, V), 1e-4);

	float3 L;
	float pdf;
	[branch] if (roughness < kMirrorRoughness)
	{
		L = reflect(-V, N);
		pdf = kMirrorPdf;
	}
	else
	{
		const float alpha = roughness * roughness;
		const float3 up = abs(N.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
		const float3 T = normalize(cross(up, N));
		const float3 B = cross(N, T);
		const float3 Ve = float3(dot(V, T), dot(V, B), NdotV);
		const float3 He = SampleVndf(Ve, alpha, LobeSample(dtid.xy, FrameIndex));
		const float3 H = He.x * T + He.y * B + He.z * N;
		L = reflect(-V, H);
		pdf = VndfReflectionPdf(alpha * alpha, NdotV, saturate(He.z));
		if (dot(L, N) <= 0) {
			OutRay[dtid.xy] = 0;
			OutRayInfo[dtid.xy] = float2(0, 1);
			return;
		}
	}

	const float pixelSize = viewZ * abs(NDCToViewMul.y) * RcpWorkSize.y;
	const float3 origin = P + N * pixelSize;
	if (origin.z <= 0.01 || dot(L, N) <= 0) {
		OutRay[dtid.xy] = 0;
		OutRayInfo[dtid.xy] = float2(0, 1);
		return;
	}
	const float3 screenOrigin = ViewToScreen(origin);
	const float rayLength = min(MaxDistance, L.z < 0 ? max(0.0, (origin.z - 0.01) / -L.z) * 0.99 : MaxDistance);
	const float3 screenDirection = ViewToScreen(origin + L * rayLength) - screenOrigin;

	bool validHit;
	const float3 hit = HiZMarch(screenOrigin, screenDirection, validHit);

	float confidence = 0;
	float occlusion = 1;
	float3 hitView = 0;
	[branch] if (validHit)
	{
		hitView = ScreenToView(hit);
		const float2 hitTexUV = WorkToTexUV(hit.xy);
		const float sceneZ = Depth.SampleLevel(samplerPointClamp, hitTexUV, 0);
		const float depthMatch = 1.0 - smoothstep(0.0, Thickness, abs(hitView.z - sceneZ));
		const float hitT = length(hitView - origin);
		const bool selfHit = all(abs(hit.xy - uv) < RcpWorkSize);

		const float2 edge = min(hit.xy, 1 - hit.xy);
		// A hit within a pixel of the origin is the surface itself: neither a reflection nor an occluder.
		float trust = selfHit ? 0.0 : saturate(min(edge.x, edge.y) / max(EdgeFade, 1e-3));
		trust *= 1 - smoothstep(0.75, 1.0, hitT / MaxDistance);
		trust *= 1 - smoothstep(RoughnessCutoff * 0.7, RoughnessCutoff, roughness);
		trust *= depthMatch * depthMatch;

		const float3 hitN = NormalRough.SampleLevel(samplerPointClamp, hitTexUV, 0).xyz;
		const float facing = saturate(-dot(hitN, L) * 4.0);
		confidence = trust * facing;
		occlusion = 1 - trust * (1 - facing) * OcclusionStrength;
	}

	// RayInfo uses half precision. Keep hit/direction encoding consistent after quantization.
	confidence = confidence >= 1e-4 ? confidence : 0;
	OutRay[dtid.xy] = float4(confidence > 0 ? hitView : L, pdf);
	OutRayInfo[dtid.xy] = float2(confidence, occlusion);
}
