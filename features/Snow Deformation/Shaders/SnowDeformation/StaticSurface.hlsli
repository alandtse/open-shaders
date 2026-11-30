#ifndef __SNOW_DEFORMATION_STATIC_SURFACE_HLSLI__
#define __SNOW_DEFORMATION_STATIC_SURFACE_HLSLI__

// Capture depth is ordinary D3D depth (0 near, 1 far), and the supplied
// matrices are mutually inverse in a stable capture-relative coordinate frame.
// Class must be written by the same depth-winning fragment as the depth.
#define SD_CAPTURE_EMPTY 0u
#define SD_CAPTURE_LANDSCAPE 1u
#define SD_CAPTURE_STATIC 2u
#define SD_CAPTURE_BLOCKER 3u

static const int2 SDStaticDirections[8]={int2(1,0),int2(-1,0),int2(0,1),int2(0,-1),int2(1,1),int2(-1,1),int2(1,-1),int2(-1,-1)};
#define SD_STATIC_SUMMARY_TILE 16

struct StaticSurfaceSample
{
    float3 position;
    uint kind;
};

bool SDCaptureSupportsSnow(uint kind)
{
    return kind == SD_CAPTURE_STATIC || kind == SD_CAPTURE_LANDSCAPE;
}

bool SDReadSurface(Texture2D<float> depthTexture, Texture2D<uint> classTexture,
    int2 pixel, uint2 dims, float4x4 clipToCapture, out StaticSurfaceSample sample)
{
    sample.position = 0.0;
    sample.kind = SD_CAPTURE_EMPTY;
    if (any(pixel < 0) || any(pixel >= int2(dims)))
        return false;
    const float depth = depthTexture.Load(int3(pixel, 0));
    const uint kind = classTexture.Load(int3(pixel, 0));
    if (!(depth >= 0.0 && depth < 1.0) || kind == SD_CAPTURE_EMPTY)
        return false;
    const float2 uv = (float2(pixel) + 0.5) / float2(dims);
    const float4 position = mul(clipToCapture, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
    if (!all(isfinite(position)) || abs(position.w) < 1e-6)
        return false;
    sample.position = position.xyz / position.w;
    sample.kind = kind;
    return all(isfinite(sample.position));
}

// One-sided slope estimates prevent sampling across a step. Both samples
// must be on a supported surface; do not treat blockers as continuous snow.
bool SDOneSidedSlope(Texture2D<float> depthTexture, Texture2D<uint> classTexture,
    int2 pixel, int2 direction, uint2 dims, float4x4 clipToCapture,
    StaticSurfaceSample centre, float maxResidual, out float2 xy, out float dz, out float error)
{
    StaticSurfaceSample a, b;
    xy = 0.0;
    dz = 0.0;
    error = 1e20;
    if (!SDReadSurface(depthTexture, classTexture, pixel + direction, dims, clipToCapture, a) ||
        !SDReadSurface(depthTexture, classTexture, pixel + 2 * direction, dims, clipToCapture, b) ||
        !SDCaptureSupportsSnow(a.kind) || !SDCaptureSupportsSnow(b.kind))
        return false;
    xy = a.position.xy - centre.position.xy;
    dz = a.position.z - centre.position.z;
    error = abs(b.position.z - a.position.z - dz);
    return dot(xy, xy) > 1e-8 && error <= maxResidual;
}

bool SDAxisSlope(Texture2D<float> depthTexture, Texture2D<uint> classTexture,
    int2 pixel, int2 axis, uint2 dims, float4x4 clipToCapture,
    StaticSurfaceSample centre, float maxResidual, out float2 xy, out float dz)
{
    float2 xp, xn;
    float zp, zn, ep, en;
    const bool vp = SDOneSidedSlope(depthTexture, classTexture, pixel, axis, dims, clipToCapture, centre, maxResidual, xp, zp, ep);
    const bool vn = SDOneSidedSlope(depthTexture, classTexture, pixel, -axis, dims, clipToCapture, centre, maxResidual, xn, zn, en);
    const bool positive = vp && (!vn || ep < en || (ep == en && abs(zp) <= abs(zn)));
    xy = positive ? xp : xn;
    dz = positive ? zp : zn;
    return vp || vn;
}

bool SDEstimateGradient(Texture2D<float> depthTexture, Texture2D<uint> classTexture,
    int2 pixel, uint2 dims, float4x4 clipToCapture, StaticSurfaceSample centre,
    float maxResidual, float minNormalZ, out float2 gradient)
{
    gradient = 0.0;
    float2 x, y;
    float zx, zy;
    if (!SDAxisSlope(depthTexture, classTexture, pixel, int2(1, 0), dims, clipToCapture, centre, maxResidual, x, zx) ||
        !SDAxisSlope(depthTexture, classTexture, pixel, int2(0, 1), dims, clipToCapture, centre, maxResidual, y, zy))
        return false;
    const float determinant = x.x * y.y - x.y * y.x;
    if (abs(determinant) < 1e-8)
        return false;
    gradient = float2(zx * y.y - zy * x.y, x.x * zy - y.x * zx) / determinant;
    return all(isfinite(gradient)) && rsqrt(1.0 + dot(gradient, gradient)) >= minNormalZ;
}

float SDPlaneResidual(float3 a, float3 b, float2 gradient)
{
    return abs(b.z - a.z - dot(gradient, b.xy - a.xy));
}

float SDSurfaceDistance(float2 delta, float2 gradient)
{
    const float rise = dot(gradient, delta);
    return sqrt(dot(delta, delta) + rise * rise);
}

float SDTaper(float edgeDistance, float untaperedRaise)
{
    // Along-surface distance and vertical thickness are both in game units.
    // Quintic easing has zero first and second derivatives at both endpoints.
    const float width = max(untaperedRaise * 1.5, 1e-3);
    const float t = saturate(edgeDistance / width);
    return t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
}

bool SDProjectPixel(float3 capturePosition, float4x4 captureToClip, uint2 dims,
    out float2 texel)
{
    texel = 0.0;
    const float4 clip = mul(captureToClip, float4(capturePosition, 1.0));
    if (!all(isfinite(clip)) || abs(clip.w) < 1e-6)
        return false;
    const float3 ndc = clip.xyz / clip.w;
    const float2 uv = float2(ndc.x, -ndc.y) * 0.5 + 0.5;
    texel = uv * float2(dims) - 0.5;
    return all(uv >= 0.0) && all(uv < 1.0) && ndc.z >= 0.0 && ndc.z < 1.0;
}

// Plane texture is computed from the capture; xy=gradient, z=conservative
// edge distance, w=valid. Elevation is always reconstructed from depth.
// Filter by support and plane consistency; do not blend two floors.
// A compatible landscape neighbor can contribute at a continuous seam.
bool SDMatchStaticSurface(Texture2D<float> depthTexture, Texture2D<uint> classTexture,
    Texture2D<float4> planeTexture, float3 capturePosition, uint2 dims,
    float4x4 captureToClip, float4x4 clipToCapture, float matchTolerance,
    out float3 surface, out float2 gradient, out float edgeDistance, out float confidence)
{
    surface = 0.0;
    gradient = 0.0;
    edgeDistance = 0.0;
    confidence = 0.0;
    float2 texel;
    if (!SDProjectPixel(capturePosition, captureToClip, dims, texel))
        return false;
    const int2 base = int2(floor(texel));
    const float2 f = frac(texel);
    float heightSum = 0.0;
    float staticWeight = 0.0;
    [unroll] for (int y = 0; y < 2; ++y) {
        [unroll] for (int x = 0; x < 2; ++x) {
            const int2 pixel = base + int2(x, y);
            StaticSurfaceSample s;
            if (!SDReadSurface(depthTexture, classTexture, pixel, dims, clipToCapture, s) || !SDCaptureSupportsSnow(s.kind))
                continue;
            const float4 plane = planeTexture.Load(int3(pixel, 0));
            const float height = s.position.z + dot(plane.xy, capturePosition.xy - s.position.xy);
            if (plane.w < 0.5 || abs(height - capturePosition.z) > matchTolerance)
                continue;
            const float w = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y);
            confidence += w;
            staticWeight += s.kind == SD_CAPTURE_STATIC ? w : 0.0;
            heightSum += w * height;
            gradient += w * plane.xy;
            edgeDistance += w * plane.z;
        }
    }
    // Require a strong local majority, and use the remaining confidence as a
    // displacement fade, not as material excavation.
    if (confidence < 0.5 || staticWeight <= 1e-4)
        return false;
    surface = float3(capturePosition.xy, heightSum / confidence);
    gradient /= confidence;
    edgeDistance /= confidence;
    confidence = smoothstep(0.5, 1.0, confidence);
    return confidence > 0.0;
}

#endif
