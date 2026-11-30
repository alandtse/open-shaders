#ifndef SD_STATIC_PARAMS
#define SD_STATIC_PARAMS
cbuffer StaticParams : register(b1)
{
    float4x4 StaticClipToCapture;
    float4x4 StaticCaptureToClip;
    float4 StaticEye; // xyz capture eye, w valid
    float4 StaticPlayer; // xy player, z blanket height, w decay
    float4 StaticOrigin; // xy field origin, zw previous field origin
    float4 StaticSnapshotEye; // xyz shared-data camera origin, w previous field valid
    float4 StaticDrawOffset; // camera origin minus capture eye
    float4 StaticTuning; // residual, normal threshold, match tolerance, cell size
    float4x4 StaticPreviousClipToCapture;
    float4x4 StaticPreviousCaptureToClip;
    float4 StaticPreviousEye;
};
#endif
