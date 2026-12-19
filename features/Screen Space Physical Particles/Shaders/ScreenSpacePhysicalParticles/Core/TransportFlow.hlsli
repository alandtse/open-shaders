// The overhead texture is uncapped at the player collision band. Use point loads
// to keep a roof and the ground below its eave from blending into a false ramp.
bool STReadRoof(Texture2D<float> field, float2 xy, out float z)
{
	z = -100000;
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

// 0 = ordinary SSPP flight, 1 = near-surface transport, 2 = first crossing of a drop.
// Only adjust vertical velocity over continuous geometry. Never snap a particle to a roof.
// The regular swept collision query still handles any intervening wall or obstruction.
uint STGlide(Texture2D<float> field, float3 pos, float dt, float grain, inout float3 velocity)
{
	float speed = length(velocity.xy);
	if (dt <= 0 || speed < 18 || !all(isfinite(velocity)))
		return 0;
	float z0, z1;
	if (!STReadRoof(field, pos.xy, z0) || !STReadRoof(field, pos.xy + velocity.xy * dt, z1))
		return 0;
	float gap = pos.z - z0;
	if (gap < 0 || gap > 26)
		return 0;
	if (z1 < z0 - 32)
		return 2;
	float distanceXY = speed * dt;
	if (abs(z1 - z0) > min(24, 6 + 1.3 * distanceXY))
		return 0;

	// Estimate pitch over several texels to avoid reacting to each step in a sloped capture.
	float ahead;
	float span = max(distanceXY, 12.0);
	if (!STReadRoof(field, pos.xy + velocity.xy * (span / speed), ahead))
		return 0;
	float pitch = (ahead - z0) / span;
	// Let momentum carry the grain past a lip. Do not steer into the drop.
	if (abs(pitch) > 1.4)
		return 0;
	float clearance = 6.0 + 6.0 * frac(grain * 31.89);
	float target = clamp(speed * pitch, -155.0, 180.0) + clamp((clearance - gap) * 9, -70, 65);
	float response = (1 - exp(-18 * dt)) * (1 - smoothstep(16, 26, gap));
	velocity.z += clamp((target - velocity.z) * response, -1150 * dt, 1650 * dt);
	return 1;
}
