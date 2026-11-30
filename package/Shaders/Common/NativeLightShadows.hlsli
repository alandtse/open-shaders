#ifndef NATIVE_LIGHT_SHADOWS_HLSLI
#define NATIVE_LIGHT_SHADOWS_HLSLI
#include "Common/NativeLightShadowSlot.hlsli"

#ifdef NATIVE_LLF
Texture2DArray<uint> NativeLightShadowWords : register(t57);
Texture2DArray<uint> PreviousNativeLightShadowWords : register(t58);
Texture2D<float> NativeLightReceiverDepth : register(t59);
// t60: Terrain Shadows; t61: LOD Shadows ray bounds.
Texture2D<float> PreviousNativeLightReceiverDepth : register(t62);

// Receiver coordinates and compatibility depend on the pixel, not the emitter.
// Prepare both parity choices once before entering the clustered light loop.
struct NativeReceiverSample
{
    uint2 pixel;
    uint2 neighbor;
    uint3 extent;
    bool valid;
    bool neighborValid;
};
struct NativeVisibilityContext
{
    NativeReceiverSample current;
    NativeReceiverSample previous;
};

bool NativeDepthCompatible(Texture2D<float> receiverDepth, uint2 pixel, uint2 extent, float receiverDistance, float tolerance)
{
    if (any(pixel >= extent)) return false;
    float z = receiverDepth.Load(int3(pixel, 0));
    return z > 0.0 && z < 1.0 && abs(SharedData::GetScreenDepth(z) - receiverDistance) <= tolerance;
}

NativeReceiverSample PrepareNativeReceiver(Texture2DArray<uint> words, Texture2D<float> receiverDepth, uint2 pixel, float distance, float tolerance)
{
    NativeReceiverSample result = (NativeReceiverSample)0;
    words.GetDimensions(result.extent.x, result.extent.y, result.extent.z);
    uint2 depthExtent;
    receiverDepth.GetDimensions(depthExtent.x, depthExtent.y);
    result.pixel = pixel;
    result.neighbor = uint2(pixel.x > 0u ? pixel.x - 1u : pixel.x + 1u, pixel.y);
    if (result.extent.z == 0u || pixel.y >= result.extent.y || pixel.x >= result.extent.x * 2u) return result;
    result.valid = NativeDepthCompatible(receiverDepth, pixel, depthExtent, distance, tolerance);
    result.neighborValid = result.neighbor.x < result.extent.x * 2u && NativeDepthCompatible(receiverDepth, result.neighbor, depthExtent, distance, tolerance);
    [branch] if (!result.neighborValid) {
        result.neighbor = pixel + uint2(1u, 0u);
        result.neighborValid = result.neighbor.x < result.extent.x * 2u && NativeDepthCompatible(receiverDepth, result.neighbor, depthExtent, distance, tolerance);
    }
    return result;
}

NativeVisibilityContext PrepareNativeLightVisibility(uint2 pixel, float depth, bool enabled)
{
    NativeVisibilityContext context = (NativeVisibilityContext)0;
    [branch] if (enabled && depth > 0.0 && depth < 1.0) {
        float distance = SharedData::GetScreenDepth(depth);
        float tolerance = max(2.0, abs(distance) * 0.002);
        context.current = PrepareNativeReceiver(NativeLightShadowWords, NativeLightReceiverDepth, pixel, distance, tolerance);
        context.previous = PrepareNativeReceiver(PreviousNativeLightShadowWords, PreviousNativeLightReceiverDepth, pixel, distance, tolerance);
    }
    return context;
}

bool NativeWordCoordinate(NativeReceiverSample sample, uint index, bool checker, uint phase, out int4 coord)
{
    bool useNeighbor = checker && (((sample.pixel.x ^ sample.pixel.y ^ phase) & 1u) != 0u);
    uint2 pixel = useNeighbor ? sample.neighbor : sample.pixel;
    bool valid = useNeighbor ? sample.neighborValid : sample.valid;
    if (checker) pixel.x >>= 1u;
    coord = int4(pixel, index >> 5u, 0);
    return valid && index != kNoLightShadowIndex && (index >> 5u) < sample.extent.z && pixel.x < sample.extent.x;
}

bool NativeLightVisibility(uint packed, NativeVisibilityContext context, out float value)
{
    value = 1.0;
    uint index = LightShadowCurrent(packed);
    [branch] if (index == kNoLightShadowIndex) return false;
    bool checker = (packed & kLightShadowCheckerboard) != 0u;
    uint phase = (packed & kLightShadowPhase) != 0u ? 1u : 0u;
    uint previousIndex = LightShadowPrevious(packed);
    int4 currentCoord, previousCoord;
    bool valid = NativeWordCoordinate(context.current, index, checker, phase, currentCoord);
    bool history = NativeWordCoordinate(context.previous, previousIndex, true, phase ^ 1u, previousCoord) && checker;
    float sum = 0.0;
    [branch] if (valid)
        sum += (NativeLightShadowWords.Load(currentCoord) & (1u << (index & 31u))) == 0u ? 1.0 : 0.0;
    [branch] if (history)
        sum += (PreviousNativeLightShadowWords.Load(previousCoord) & (1u << (previousIndex & 31u))) == 0u ? 1.0 : 0.0;
    float count = float(valid) + float(history);
    value = count > 0.0 ? sum / max(count, 1.0) : 1.0;
    return valid || history;
}
#else
// The existing LLF ABI remains shared, but baseline shaders do not compile
// native texture queries or shadow reconstruction.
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
