#ifndef NATIVE_LIGHT_SHADOWS_HLSLI
#define NATIVE_LIGHT_SHADOWS_HLSLI
#include "Common/NativeLightShadowSlot.hlsli"

#ifdef NATIVE_LLF
Texture2DArray<uint> NativeLightShadowWords : register(t57);
Texture2DArray<uint> PreviousNativeLightShadowWords : register(t58);
Texture2D<float> NativeLightReceiverDepth : register(t59);
// t60: Terrain Shadows; t61: LOD Shadows ray bounds.
Texture2D<float> PreviousNativeLightReceiverDepth : register(t62);
Texture2DArray<uint> OlderNativeLightShadowWords : register(t63);
Texture2D<float> OlderNativeLightReceiverDepth : register(t64);

// A compact 5x5 mask of depth-compatible samples, prepared once per
// receiver, not per light. Each age has its own depth and parity.
struct NativeReceiverSample
{
    int2 logical;
    uint2 pixel;
    uint3 extent;
    uint2 depthExtent;
    uint mask;
    uint scale;
    bool checker;
};
struct NativeVisibilityContext
{
    NativeReceiverSample current;
    NativeReceiverSample previous;
    NativeReceiverSample older;
};

bool NativeDepthCompatible(Texture2D<float> receiverDepth, uint2 pixel, uint2 extent, float receiverDistance, float tolerance)
{
    if (any(pixel >= extent)) return false;
    float z = receiverDepth.Load(int3(pixel, 0));
    return z > 0.0 && z < 1.0 && abs(SharedData::GetScreenDepth(z) - receiverDistance) <= tolerance;
}

uint2 NativeRenderPixel(int2 logical, NativeReceiverSample sample)
{
    return min(uint2(logical) * sample.scale + sample.scale / 2u, sample.depthExtent - 1u);
}

bool NativeCandidate(Texture2D<float> receiverDepth, NativeReceiverSample sample, int2 logical, uint phase, float distance, float tolerance)
{
    if (any(logical < 0)) return false;
    uint2 coord = uint2(logical);
    if (sample.checker) {
        if (((coord.x ^ coord.y ^ phase) & 1u) != 0u) return false;
        coord.x >>= 1u;
    }
    if (any(coord >= sample.extent.xy) || any(uint2(logical) >= (sample.depthExtent + sample.scale - 1u) / sample.scale)) return false;
    return NativeDepthCompatible(receiverDepth, NativeRenderPixel(logical, sample), sample.depthExtent, distance, tolerance);
}

NativeReceiverSample PrepareNativeReceiver(Texture2DArray<uint> words, Texture2D<float> receiverDepth, uint2 pixel, float distance, float tolerance, uint quality, uint phase, int radius, bool filterDirect)
{
    NativeReceiverSample result = (NativeReceiverSample)0;
    words.GetDimensions(result.extent.x, result.extent.y, result.extent.z);
    receiverDepth.GetDimensions(result.depthExtent.x, result.depthExtent.y);
    if (any(result.extent == 0u) || any(result.depthExtent == 0u) || any(pixel >= result.depthExtent)) return result;
    result.pixel = pixel;
    result.scale = quality == 3u ? 2u : 1u;
    result.checker = quality == 1u;
    result.logical = int2(pixel / result.scale);
    bool center = NativeCandidate(receiverDepth, result, result.logical, phase, distance, tolerance);
    if (quality == 4u || (!filterDirect && center && all(NativeRenderPixel(result.logical, result) == pixel))) {
        result.mask = center ? (1u << 12u) : 0u;
        return result;
    }
    [loop] for (int y = -radius; y <= radius; ++y)
        [loop] for (int x = -radius; x <= radius; ++x)
            if (NativeCandidate(receiverDepth, result, result.logical + int2(x, y), phase, distance, tolerance))
                result.mask |= 1u << uint((y + 2) * 5 + x + 2);
    return result;
}

NativeVisibilityContext PrepareNativeLightVisibility(uint2 pixel, float depth, bool enabled)
{
    NativeVisibilityContext context = (NativeVisibilityContext)0;
    [branch] if (enabled && depth > 0.0 && depth < 1.0) {
        const uint config = SharedData::lightLimitFixSettings.NativeShadowConfig;
        const uint quality = config & 255u;
        const uint phase = (config >> 8u) & 1u;
        const bool filterDirect = (config & 512u) != 0u;
        const int radius = int(min(config >> 16u, 2u));
        float distance = SharedData::GetScreenDepth(depth);
        float tolerance = max(SharedData::lightLimitFixSettings.NativeShadowDepthTolerance, abs(distance) * SharedData::lightLimitFixSettings.NativeShadowRelativeTolerance);
        context.current = PrepareNativeReceiver(NativeLightShadowWords, NativeLightReceiverDepth, pixel, distance, tolerance, quality, phase, radius, filterDirect);
        [branch] if (quality != 4u) {
            context.previous = PrepareNativeReceiver(PreviousNativeLightShadowWords, PreviousNativeLightReceiverDepth, pixel, distance, tolerance, quality, phase ^ 1u, radius, filterDirect);
            context.older = PrepareNativeReceiver(OlderNativeLightShadowWords, OlderNativeLightReceiverDepth, pixel, distance, tolerance, quality, phase, radius, filterDirect);
        }
    }
    return context;
}

bool NativeSampleFrame(Texture2DArray<uint> words, NativeReceiverSample sample, uint index, out float value)
{
    value = 1.0;
    if (index == kNoLightShadowIndex || sample.mask == 0u || (index >> 5u) >= sample.extent.z) return false;
    // Raw and directly sampled pixels take a single load without a loop.
    if (sample.mask == (1u << 12u)) {
        uint2 coord = uint2(sample.logical);
        if (sample.checker) coord.x >>= 1u;
        uint word = words.Load(int4(coord, index >> 5u, 0));
        value = (word & (1u << (index & 31u))) == 0u ? 1.0 : 0.0;
        return true;
    }
    uint mask = sample.mask;
    float weighted = 0.0, total = 0.0;
    [loop] while (mask != 0u) {
        uint bit = uint(firstbitlow(mask));
        mask &= mask - 1u;
        int2 logical = sample.logical + int2(int(bit % 5u) - 2, int(bit / 5u) - 2);
        uint2 coord = uint2(logical);
        if (sample.checker) coord.x >>= 1u;
        float2 delta = float2(NativeRenderPixel(logical, sample)) - float2(sample.pixel);
        float weight = rcp(1.0 + dot(delta, delta));
        uint word = words.Load(int4(coord, index >> 5u, 0));
        weighted += (word & (1u << (index & 31u))) == 0u ? weight : 0.0;
        total += weight;
    }
    value = weighted / max(total, 1e-6);
    return total > 0.0;
}

bool NativeLightVisibility(uint packed, NativeVisibilityContext context, out float value)
{
    value = 1.0;
    uint index = LightShadowCurrent(packed);
    [branch] if (index == kNoLightShadowIndex) return false;
    float current, previous, older;
    bool valid = NativeSampleFrame(NativeLightShadowWords, context.current, index, current);
    bool history = NativeSampleFrame(PreviousNativeLightShadowWords, context.previous, LightShadowPrevious(packed), previous);
    bool history2 = NativeSampleFrame(OlderNativeLightShadowWords, context.older, LightShadowOlder(packed), older);
    float count = float(valid) + float(history) + float(history2);
    value = count > 0.0 ? ((valid ? current : 0.0) + (history ? previous : 0.0) + (history2 ? older : 0.0)) / count : 1.0;
    return valid || history || history2;
}
#else
struct NativeVisibilityContext { uint unused; };
NativeVisibilityContext PrepareNativeLightVisibility(uint2 pixel, float depth, bool enabled)
{
    return (NativeVisibilityContext)0;
}
bool NativeLightVisibility(uint packed, NativeVisibilityContext context, out float value)
{
    value = 1.0;
    return false;
}
#endif
#endif
