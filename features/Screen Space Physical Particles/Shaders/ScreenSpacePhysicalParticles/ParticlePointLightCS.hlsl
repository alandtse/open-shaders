// LightLimitFix.hlsli samples through LinearSampler; declare it before the include.
SamplerState LinearSampler : register(s0);

#include "Common/FrameBuffer.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
#include "ScreenSpacePhysicalParticles/ParticlePointLights.hlsli"
#include "ScreenSpacePhysicalParticles/SnowTerminal.hlsli"

#define SSPP_POINT_LIGHT_THREADS 256

cbuffer PointLightParams : register(b4)
{
	uint VisibleBase;
	uint Capacity;
	uint RenderClass;
	uint NativeEffect;
	uint ApplyShadow;
	uint3 PointLightPadding;
};

StructuredBuffer<uint> VisibleIDs : register(t0);
StructuredBuffer<uint> Counters : register(t1);
StructuredBuffer<float4> PositionAge : register(t2);
StructuredBuffer<SnowTerminal> SettledSnow : register(t3);
ByteAddressBuffer SettledArgs : register(t4);
RWStructuredBuffer<float4> LightOutput : register(u0);
RWByteAddressBuffer SettledDispatchArgs : register(u1);

[numthreads(SSPP_POINT_LIGHT_THREADS, 1, 1)] void VisibleMain(uint3 dispatchID : SV_DispatchThreadID) {
	const uint count = min(Counters[SSPPRenderCounterBase + RenderClass], Capacity);
	if (dispatchID.x >= count)
		return;

	const uint particleID = VisibleIDs[VisibleBase + dispatchID.x];
	if (particleID >= Capacity)
		return;

	const float3 cameraRelative = PositionAge[particleID].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
	LightOutput[particleID] = float4(ParticlePointLights::Accumulate(cameraRelative, NativeEffect != 0u, ApplyShadow != 0u), 0.0f);
}

	[numthreads(1, 1, 1)] void SettledDispatchMain()
{
	const uint count = min(SettledArgs.Load(SnowArgRecordCountOffset), Capacity);
	SettledDispatchArgs.Store3(0, uint3((count + SSPP_POINT_LIGHT_THREADS - 1u) / SSPP_POINT_LIGHT_THREADS, 1u, 1u));
}

[numthreads(SSPP_POINT_LIGHT_THREADS, 1, 1)] void SettledMain(uint3 dispatchID : SV_DispatchThreadID) {
	const uint count = min(SettledArgs.Load(SnowArgRecordCountOffset), Capacity);
	if (dispatchID.x >= count)
		return;

	const SnowTerminal snow = SettledSnow[dispatchID.x];
	const float3 cameraRelative = snow.PositionBirth.xyz - FrameBuffer::CameraPosAdjust[0].xyz;
	LightOutput[dispatchID.x] = float4(ParticlePointLights::Accumulate(cameraRelative, false, ApplyShadow != 0u), 0.0f);
}
