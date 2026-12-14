#ifndef SSPP_NATIVE_PARTICLE_BILLBOARD
#define SSPP_NATIVE_PARTICLE_BILLBOARD

// Flags: 1 = velocity orientation, 2 = speed-to-aspect; aspect = base/end ratios, speed = world-unit thresholds.
float2 NativeBillboardOffset(float2 corner, float2 velocity, float angle,
	uint flags, float2 aspect, float2 speed)
{
	if (flags == 0) {
		float s, c;
		sincos(angle, s, c);
		return float2(c * corner.x - s * corner.y, s * corner.x + c * corner.y);
	}
	float speedSquared = dot(velocity, velocity);
	float ratio = aspect.x;
	if ((flags & 2) != 0)
		ratio = lerp(aspect.x, aspect.y, saturate((sqrt(speedSquared) - speed.x) / (speed.y - speed.x)));
	float2 up = float2(0, 1);
	if ((flags & 1) != 0 && speedSquared > EPSILON_LENGTH_SQ_INVERSE)
		up = velocity * rsqrt(speedSquared);
	float2 right = float2(up.y, -up.x);
	return right * corner.x + up * (corner.y / ratio);
}

#endif
