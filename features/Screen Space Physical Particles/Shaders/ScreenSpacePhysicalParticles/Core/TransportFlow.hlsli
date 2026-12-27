#include "Common/SnowTransportLayout.hlsli"
static const uint STGlideNone = 0u, STGlideSteer = 1u, STGlideDrop = 2u;
static const float STCrossedDropContact = -11.0;
// The overhead texture is uncapped at the player collision band. Use point loads
// to keep a roof and the ground below its eave from blending into a false ramp.
bool STReadRoof(Texture2D<float> field, float2 xy, out float z)
{
	z = STInvalidHeight;
	if (SolidHeightAvailable == 0 || SolidHeightHalfExtent <= 0)
		return false;
	float2 uv = .5 + (xy - SolidHeightCenter) * float2(.5, -.5) / SolidHeightHalfExtent;
	if (any(uv < 0) || any(uv >= 1))
		return false;
	uint w, h;
	field.GetDimensions(w, h);
	if (w == 0 || h == 0)
		return false;
	z = field.Load(int3(int2(uv * float2(w, h)), 0));
	return isfinite(z) && z > SSPP_MISSING_HEIGHT;
}

// Swept collision owns contact. Steering across a drop would pin grains to the roof.
uint STGlide(Texture2D<float> field, float3 pos, float dt, float grain, inout float3 velocity)
{
	const float minSpeed = 18, maxGap = 26, dropFadeStart = 16;
	const float minPitchSpan = 12, maxPitch = 1.4;
	const float clearanceSeed = 31.89, responseRate = 18;
	const float2 correctionLimit = float2(-1150, 1650);
	const float maxStepRise = 24, stepRiseBase = 6, stepRiseSlope = 1.3;
	const float minClearance = 6, clearanceSpread = 6;
	const float clearanceGain = 9;
	const float2 pitchSpeedRange = float2(-155, 180);
	const float2 clearanceCorrectionLimit = float2(-70, 65);
	float speed = length(velocity.xy);
	if (dt <= 0 || speed < minSpeed || !all(isfinite(velocity)))
		return STGlideNone;
	float z0, z1;
	if (!STReadRoof(field, pos.xy, z0) || !STReadRoof(field, pos.xy + velocity.xy * dt, z1))
		return STGlideNone;
	float gap = pos.z - z0;
	if (gap < 0 || gap > maxGap)
		return STGlideNone;
	if (z1 < z0 - STMinDrop)
		return STGlideDrop;
	float distanceXY = speed * dt;
	if (abs(z1 - z0) > min(maxStepRise, stepRiseBase + stepRiseSlope * distanceXY))
		return STGlideNone;

	// Estimate pitch over several texels to avoid reacting to each step in a sloped capture.
	float ahead;
	float span = max(distanceXY, minPitchSpan);
	if (!STReadRoof(field, pos.xy + velocity.xy * (span / speed), ahead))
		return STGlideNone;
	float pitch = (ahead - z0) / span;
	// Let momentum carry the grain past a lip. Do not steer into the drop.
	if (abs(pitch) > maxPitch)
		return STGlideNone;
	float clearance = minClearance + clearanceSpread * frac(grain * clearanceSeed);
	float target = clamp(speed * pitch, pitchSpeedRange.x, pitchSpeedRange.y) + clamp((clearance - gap) * clearanceGain, clearanceCorrectionLimit.x, clearanceCorrectionLimit.y);
	float response = (1 - exp(-responseRate * dt)) * (1 - smoothstep(dropFadeStart, maxGap, gap));
	velocity.z += clamp((target - velocity.z) * response, correctionLimit.x * dt, correctionLimit.y * dt);
	return STGlideSteer;
}
