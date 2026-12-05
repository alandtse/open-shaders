#ifndef NATIVE_ALPHA_COVERAGE_HLSLI
#define NATIVE_ALPHA_COVERAGE_HLSLI
// Dynamic alpha triangles have a stable reserved InstanceID; primitive indices address 64-byte records.
ByteAddressBuffer NativeAlphaWords : register(t6);
ByteAddressBuffer NativeStaticAlphaWords : register(t7);
ByteAddressBuffer NativeNpcAlphaWords : register(t8);
ByteAddressBuffer NativePlayerAlphaWords : register(t9);
static const uint kNativeAlphaInstanceID = 0x00ffffffu;
int NativeAlphaAddress(int p, int n, bool wrap)
{
	return wrap ? (p % n + n) % n : clamp(p, 0, n - 1);
}
float NativeAlphaTexel(ByteAddressBuffer words, int2 p, uint4 textureInfo)
{
	const int x = NativeAlphaAddress(p.x, int(textureInfo.z), (textureInfo.x & 2u) != 0u);
	const int y = NativeAlphaAddress(p.y, int(textureInfo.w), (textureInfo.x & 1u) != 0u);
	const uint index = uint(y) * textureInfo.z + uint(x);
	const uint word = words.Load((textureInfo.y + (index >> 2u)) * 4u);
	return float((word >> ((index & 3u) * 8u)) & 255u) / 255.0f;
}
bool NativeAlphaCompare(float alpha, float threshold, uint comparison)
{
	switch (comparison) {
	case 0u: return true;
	case 1u: return alpha < threshold;
	case 2u: return alpha == threshold;
	case 3u: return alpha <= threshold;
	case 4u: return alpha > threshold;
	case 5u: return alpha != threshold;
	case 6u: return alpha >= threshold;
	default: return false;
	}
}
bool NativeAlphaAcceptFrom(ByteAddressBuffer words, uint primitive, float2 bary)
{
	const uint base = primitive * 64u;
	const float4 a = asfloat(words.Load4(base));
	const float4 b = asfloat(words.Load4(base + 16u));
	const uint4 c = words.Load4(base + 32u);
	const uint4 d = words.Load4(base + 48u);
	const float w = 1.0f - bary.x - bary.y;
	float2 uv = a.xy * w + a.zw * bary.x + b.xy * bary.y;
	uv.x = (d.x & 2u) != 0u ? frac(uv.x) : saturate(uv.x);
	uv.y = (d.x & 1u) != 0u ? frac(uv.y) : saturate(uv.y);
	const float2 pos = uv * float2(d.zw) - 0.5f;
	const int2 p = int2(floor(pos));
	const float2 t = frac(pos);
	const float alpha = lerp(lerp(NativeAlphaTexel(words, p, d), NativeAlphaTexel(words, p + int2(1, 0), d), t.x),
		lerp(NativeAlphaTexel(words, p + int2(0, 1), d), NativeAlphaTexel(words, p + int2(1, 1), d), t.x), t.y);
	const float vertexAlpha = b.z * w + b.w * bary.x + asfloat(c.x) * bary.y;
	return NativeAlphaCompare(alpha * vertexAlpha * asfloat(c.y), asfloat(c.z), c.w);
}
bool NativeAlphaAccept(uint instance, uint primitive, float2 bary)
{
	if (instance == kNativeAlphaInstanceID)
		return NativeAlphaAcceptFrom(NativeAlphaWords, primitive, bary);
	if (instance == kNativeAlphaInstanceID - 1u)
		return NativeAlphaAcceptFrom(NativeNpcAlphaWords, primitive, bary);
	if (instance == kNativeAlphaInstanceID - 2u)
		return NativeAlphaAcceptFrom(NativePlayerAlphaWords, primitive, bary);
	return NativeAlphaAcceptFrom(NativeStaticAlphaWords, instance + primitive, bary);
}
#endif
