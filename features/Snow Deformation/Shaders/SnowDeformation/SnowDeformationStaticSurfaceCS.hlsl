#include "SnowDeformation/StaticSurface.hlsli"

Texture2D<float> CaptureDepth : register(t0);
Texture2D<uint> CaptureClass : register(t1);
RWTexture2D<float4> SurfacePlane : register(u0);

#include "SnowDeformation/StaticParams.hlsli"
#define ClipToCapture StaticClipToCapture
#define MaxResidual StaticTuning.x
#define MinNormalZ StaticTuning.y
#define MaxSearchDistance 128.0
#define MaxSearchSteps 128u

// Run on capture changes, not per tessellated vertex. The search is deliberately
// conservative: a missing/blocked neighbor or incompatible slope is a boundary.
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 dims;
    CaptureDepth.GetDimensions(dims.x, dims.y);
    if (any(id.xy >= dims))
        return;
    SurfacePlane[id.xy] = 0.0;
    const int2 pixel = int2(id.xy);
    StaticSurfaceSample centre;
    if (!SDReadSurface(CaptureDepth, CaptureClass, pixel, dims, ClipToCapture, centre) ||
        !SDCaptureSupportsSnow(centre.kind))
        return;
    float2 gradient;
    if (!SDEstimateGradient(CaptureDepth, CaptureClass, pixel, dims, ClipToCapture, centre,
        MaxResidual, MinNormalZ, gradient))
        return;

    // Project the pixel basis through the same orthographic transform. Derive
    // actual horizontal spacing from native dimensions rather than assuming
    // a 2048 texture or a particular definition of precipitation extent.
    const float4 px = mul(ClipToCapture, float4(2.0 / dims.x, 0, 0, 0));
    const float4 py = mul(ClipToCapture, float4(0, -2.0 / dims.y, 0, 0));
    const float2 dx = px.xy;
    const float2 dy = py.xy;
    if (!all(isfinite(dx)) || !all(isfinite(dy)) || min(length(dx), length(dy)) < 1e-4)
        return;
    const float safety = 0.5 * max(SDSurfaceDistance(dx + dy, gradient), SDSurfaceDistance(dx - dy, gradient));
    static const int2 dirs[8] = { int2(1,0), int2(-1,0), int2(0,1), int2(0,-1),
        int2(1,1), int2(1,-1), int2(-1,1), int2(-1,-1) };
    float nearest = MaxSearchDistance;
    [loop] for (uint direction = 0; direction < 8; ++direction) {
        const int2 step = dirs[direction];
        const float2 stepXY = dx * step.x + dy * step.y;
        const float stepDistance = SDSurfaceDistance(stepXY, gradient);
        float lastDistance = 0.0;
        bool complete = false;
        [loop] for (uint i = 1; i <= min(MaxSearchSteps, 128u); ++i) {
            const float distance = stepDistance * i;
            if (distance > nearest + stepDistance || distance > MaxSearchDistance + stepDistance) {
                complete = true;
                break;
            }
            StaticSurfaceSample s;
            if (!SDReadSurface(CaptureDepth, CaptureClass, pixel + step * int(i), dims, ClipToCapture, s) ||
                !SDCaptureSupportsSnow(s.kind) || SDPlaneResidual(centre.position, s.position, gradient) > MaxResidual) {
                nearest = min(nearest, max(0.0, distance - 0.5 * stepDistance - safety));
                complete = true;
                break;
            }
            lastDistance = distance;
        }
        // A capped search must not claim that the unchecked region is clear.
        if (!complete)
            nearest = min(nearest, max(0.0, lastDistance - safety));
    }
    SurfacePlane[id.xy] = float4(gradient, nearest, 1.0);
}
