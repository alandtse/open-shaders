#ifndef SSPP_VEGETATION_COLLISION_INCLUDED
#define SSPP_VEGETATION_COLLISION_INCLUDED

#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/VegetationMotion.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleMarkers.hlsli"

Texture2D<float> VegetationDepth : register(t11);
Texture2D<float3> VegetationMasks : register(t12);
Texture2D<float2> VegetationMotionVectors : register(t13);
Texture2D<float4> VegetationNormals : register(t14);

// Collision uses the first eye's camera; in VR its view is the left half of the stereo G-buffer.
float2 SSPPVegetationEyeSize()
{
	uint width, height;
	VegetationDepth.GetDimensions(width, height);
#ifdef VR
	width /= 2;
#endif
	return float2(width, height);
}

struct SSPPVegetationSample
{
	float3 Position;
	uint2 Pixel;
	float ClipW;
	float Footprint;
	float2 Screen;
	float DepthDelta;
};

bool SSPPSampleVegetationOffset(float3 position, int2 offset, out SSPPVegetationSample sample)
{
	sample = (SSPPVegetationSample)0;
	float3 relative = position - FrameBuffer::CameraPosAdjust[0].xyz;
	if (dot(relative, relative) > VegetationMotion::Range * VegetationMotion::Range)
		return false;
	float4 clip = mul(FrameBuffer::CameraViewProj[0], float4(relative, 1));
	if (clip.w <= 0 || clip.z < 0 || clip.z >= clip.w)
		return false;
	float2 uv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
	float2 eyeSize = SSPPVegetationEyeSize();
	if (any(eyeSize == 0))
		return false;
	sample.Screen = uv * FrameBuffer::DynamicResolutionParams1.xy * eyeSize;
	if (any(uv < 0) || any(uv >= 1))
		return false;
	int2 pixel = int2(sample.Screen) + offset;
	if (any(pixel < 0) || any(pixel >= int2(eyeSize * FrameBuffer::DynamicResolutionParams1.xy)))
		return false;
	float3 masks = VegetationMasks.Load(int3(pixel, 0));
	if (!VegetationMotion::IsVegetation(masks))
		return false;
	float depth = VegetationDepth.Load(int3(pixel, 0));
	if (depth <= 0 || depth >= 1)
		return false;
	sample.DepthDelta = clip.z - depth * clip.w;
	float2 pixelUV = uv + float2(offset) / eyeSize * FrameBuffer::DynamicResolutionParams2.xy;
	float4 surface = mul(FrameBuffer::CameraViewProjInverse[0],
		float4(pixelUV * float2(2, -2) + float2(-1, 1), depth, 1));
	sample.Position = surface.xyz / surface.w + FrameBuffer::CameraPosAdjust[0].xyz;
	sample.Pixel = pixel;
	sample.ClipW = rcp(surface.w);
	sample.Footprint = clamp(length(relative) * 2.0 / max(eyeSize.x * FrameBuffer::DynamicResolutionParams1.x, 1), 0.5, 2.0);
	return all(isfinite(sample.Position));
}

bool SSPPSampleVegetation(float3 position, out SSPPVegetationSample sample)
{
	return SSPPSampleVegetationOffset(position, 0, sample);
}

bool SSPPVegetationSupport(float3 position, float separation, out SSPPVegetationSample sample)
{
	sample = (SSPPVegetationSample)0;
	[loop] for (uint i = 0; i < 5; ++i)
	{
		int2 offset = i == 0 ? int2(0, 0) : i == 1 ? int2(-1, 0) :
		                                i == 2     ? int2(1, 0) :
		                                i == 3     ? int2(0, -1) :
		                                             int2(0, 1);
		if (SSPPSampleVegetationOffset(position, offset, sample)) {
			float tolerance = separation + sample.Footprint;
			if (dot(position - sample.Position, position - sample.Position) <= tolerance * tolerance)
				return true;
		}
	}
	return false;
}

float3 SSPPVegetationNormal(SSPPVegetationSample sample)
{
	float3 normal = GBuffer::DecodeNormal(VegetationNormals.Load(int3(sample.Pixel, 0)).xy);
	return normalize(mul((float3x3)FrameBuffer::CameraViewInverse[0], normal));
}

bool SSPPFollowVegetation(float3 position, float3 previousVelocity, float elapsed,
	float separation, out float3 moved, out float3 velocity, out float3 normal)
{
	moved = position;
	velocity = previousVelocity;
	normal = 0;
	float3 predicted = position + previousVelocity * elapsed;
	SSPPVegetationSample sample = (SSPPVegetationSample)0;
	if (!SSPPSampleVegetation(predicted, sample))
		return false;
	float4 previousClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered[0],
		float4(position - FrameBuffer::CameraPreviousPosAdjust[0].xyz, 1));
	if (previousClip.w <= 0)
		return false;
	float2 previousUV = previousClip.xy / previousClip.w * float2(.5, -.5) + .5;
	float2 motion = elapsed > 0 ? VegetationMotionVectors.Load(int3(sample.Pixel, 0)) : 0;
	float4 currentClip = mul(FrameBuffer::CameraViewProjUnjittered[0],
		float4(sample.Position - FrameBuffer::CameraPosAdjust[0].xyz, 1));
	float4 jitteredClip = mul(FrameBuffer::CameraViewProj[0],
		float4(sample.Position - FrameBuffer::CameraPosAdjust[0].xyz, 1));
	float2 jitter = (jitteredClip.xy / jitteredClip.w - currentClip.xy / currentClip.w) * float2(.5, -.5);
	float2 correctedUV = elapsed > 0 ? previousUV - motion + jitter : jitteredClip.xy / jitteredClip.w * float2(.5, -.5) + .5;
	float4 corrected = mul(FrameBuffer::CameraViewProjInverse[0],
		float4(correctedUV * float2(2, -2) + float2(-1, 1), jitteredClip.z / jitteredClip.w, 1));
	float3 query = corrected.xyz / corrected.w + FrameBuffer::CameraPosAdjust[0].xyz;
	if (!SSPPSampleVegetation(query, sample))
		return false;
	float tolerance = separation + sample.Footprint + 8;
	if (dot(sample.Position - predicted, sample.Position - predicted) > tolerance * tolerance)
		return false;
	normal = SSPPVegetationNormal(sample);
	moved = elapsed > 0 ? sample.Position : position;
	velocity = elapsed > 0 ? (moved - position) / max(elapsed, EPSILON_DIVISION_COARSE) : previousVelocity;
	return true;
}

bool SSPPVegetationContact(float3 start, float3 segment, float lengthSquared,
	float separation, SSPPVegetationSample sample, out float3 position, out float hitTime, out SSPPVegetationSample confirmed, out bool supported)
{
	position = start + segment;
	hitTime = 1;
	confirmed = (SSPPVegetationSample)0;
	supported = false;
	float approach = dot(sample.Position - start, segment);
	if (approach <= 0)
		return false;
	float t = saturate(approach / lengthSquared);
	float3 nearest = start + segment * t;
	float tolerance = separation + sample.Footprint;
	if (dot(nearest - sample.Position, nearest - sample.Position) > tolerance * tolerance)
		return false;
	hitTime = saturate(t - separation * rsqrt(lengthSquared));
	position = start + segment * hitTime;
	supported = SSPPVegetationSupport(position, separation, confirmed);
	if (!supported) {
		position = sample.Position;
		supported = SSPPVegetationSupport(position, separation, confirmed);
	}
	return true;
}

bool SSPPVegetationCrossing(float3 start, float3 segment, float lengthSquared, float separation,
	float a, float b, SSPPVegetationSample first, SSPPVegetationSample last,
	out float3 position, out float hitTime, out SSPPVegetationSample confirmed, out bool supported)
{
	position = start + segment;
	hitTime = 1;
	confirmed = (SSPPVegetationSample)0;
	supported = false;
	float denominator = first.DepthDelta - last.DepthDelta;
	if (first.DepthDelta * last.DepthDelta > 0 || abs(denominator) < EPSILON_DIVISION_FINE)
		return false;
	float t = lerp(a, b, saturate(first.DepthDelta / denominator));
	SSPPVegetationSample contact;
	if (!SSPPSampleVegetation(start + segment * t, contact))
		return false;
	return SSPPVegetationContact(start, segment, lengthSquared, separation, contact, position, hitTime, confirmed, supported);
}

bool SSPPSweepVegetation(float3 start, float3 end, float separation,
	out float3 position, out float hitTime, out SSPPVegetationSample confirmed, out bool supported)
{
	position = end;
	hitTime = 1;
	confirmed = (SSPPVegetationSample)0;
	supported = false;
	float3 relative = end - FrameBuffer::CameraPosAdjust[0].xyz;
	if (dot(relative, relative) > VegetationMotion::Range * VegetationMotion::Range)
		return false;
	float3 segment = end - start;
	float lengthSquared = max(dot(segment, segment), EPSILON_DIVISION_FINE);
	SSPPVegetationSample last, first;
	bool lastValid = SSPPSampleVegetation(end, last);
	float4 startClip = mul(FrameBuffer::CameraViewProj[0], float4(start - FrameBuffer::CameraPosAdjust[0].xyz, 1));
	float2 startScreen = (startClip.xy / max(startClip.w, EPSILON_DIVISION_FINE) * float2(.5, -.5) + .5) *
	                     FrameBuffer::DynamicResolutionParams1.xy * SSPPVegetationEyeSize();
	float2 travel = abs(last.Screen - startScreen);
	uint steps = startClip.w > 0 ? (uint)clamp(ceil(max(travel.x, travel.y)), 1, 3) : 3;
	if (steps == 1 && lastValid) {
		if (SSPPVegetationContact(start, segment, lengthSquared, separation, last, position, hitTime, confirmed, supported))
			return true;
	}
	bool firstValid = SSPPSampleVegetation(start, first);
	if (firstValid) {
		if (SSPPVegetationContact(start, segment, lengthSquared, separation, first, position, hitTime, confirmed, supported))
			return true;
		if (lastValid) {
			if (SSPPVegetationCrossing(start, segment, lengthSquared, separation,
					0, 1, first, last, position, hitTime, confirmed, supported))
				return true;
		}
	}
	float previousT = 0;
	[loop] for (uint i = 1; i < steps; ++i)
	{
		float t = float(i) / steps;
		SSPPVegetationSample sample;
		bool valid = SSPPSampleVegetation(start + segment * t, sample);
		if (valid) {
			if (SSPPVegetationContact(start, segment, lengthSquared, separation, sample, position, hitTime, confirmed, supported))
				return true;
			if (firstValid) {
				if (SSPPVegetationCrossing(start, segment, lengthSquared, separation,
						previousT, t, first, sample, position, hitTime, confirmed, supported))
					return true;
			}
		}
		first = sample;
		firstValid = valid;
		previousT = t;
	}
	if (steps > 1 && lastValid) {
		if (firstValid) {
			if (SSPPVegetationCrossing(start, segment, lengthSquared, separation,
					previousT, 1, first, last, position, hitTime, confirmed, supported))
				return true;
		}
		return SSPPVegetationContact(start, segment, lengthSquared, separation, last, position, hitTime, confirmed, supported);
	}
	return false;
}

#endif
