#ifndef NATIVE_LIGHT_FALLOFF_HLSLI
#define NATIVE_LIGHT_FALLOFF_HLSLI

float NativeLightFalloff(float4 pos, float4 cone, float4 attenuation, float d2, float distance, float3 l)
{
    float falloff = pow(saturate(1.0f - d2 / (pos.w * pos.w)), attenuation.w);
    if (attenuation.z > 0.0f)
    {
        const float edge = saturate((pos.w - distance) * attenuation.x);
        falloff = attenuation.z * edge * edge * (3.0f - 2.0f * edge) / max(d2 + attenuation.y, 1e-6f);
    }
    if (cone.w > 0.0f)
    {
        const float cosine = saturate(dot(cone.xyz, -l));
        const float c2 = cosine * cosine;
        falloff *= cosine > 0.0f ? saturate(1.0f - (1.0f - c2) * cone.w / max(c2, 1e-6f)) : 0.0f;
    }
    return falloff;
}
#endif
