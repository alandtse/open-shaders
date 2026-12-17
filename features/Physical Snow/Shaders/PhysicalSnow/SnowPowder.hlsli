#ifndef SNOW_TRANSPORT_GRAINS
#define SNOW_TRANSPORT_GRAINS
// Separate birth stream keeps low wind rejection from filtering out fragments.
uint STGrainType(float sampleValue) { return sampleValue < .70 ? 0u : (sampleValue < .95 ? 1u : 2u); }
void STGrainBirth(float sampleValue, inout float radius, inout float opacity, inout float3 velocity)
{
	uint kind = STGrainType(sampleValue);
	opacity *= lerp(.72, 1.04, frac(sampleValue * 53.87));
	if (kind == 1u) {
		radius *= 1.28;
		velocity.z *= .82;
		velocity.xy *= .89;
	} else if (kind == 2u) {
		radius *= 2.68;
		opacity *= .135;
		velocity.z *= .78;
	} else {
		velocity.z *= .86 + sampleValue * .38;
	}
}
float STPowderAlpha(float seconds, float life)
{
	float onset = smoothstep(0.0, .065, seconds);
	return onset * (1.0 - smoothstep(.52, 1.0, life));
}
float STPowderMask(float2 q, float sampleValue)
{
	uint kind = STGrainType(sampleValue);
	float seed = frac(sampleValue * 91.73);
	// Unequal bevels and a slanted pair of faces break up the silhouette.
	if (kind < 2u) {
		float2 p = float2(q.x + (.31 * seed - .15) * q.y, q.y * (1.04 + .42 * seed));
		float edge = max(abs(p.x) * 1.09, abs(p.y));
		edge = max(edge, abs(.81 * p.x + .74 * p.y) + .13 * p.y);
		edge = max(edge, abs(.72 * p.x - .87 * p.y) - .14 * p.x);
		edge = max(edge, length(q) * .94);
		float face = 1 - smoothstep(kind == 0u ? .34 : .54, .89, edge);
		return face * saturate(1 - .29 * abs(p.x + .45 * p.y));
	}
	float rim = saturate(1 - dot(q, q));
	return rim * rim;
}
// Drift variants use the unchanging birth sample, never frame time or
// screen position. The snow atlas has sixteen independently padded cells.
uint STDriftTile(float seed) { return min(15u, (uint)(frac(seed * 113.17) * 16)); }
bool STWisp(float seed, uint percent) { return frac(seed * 73.19) < percent * .01; }
// A long, tapering stream with two offset filaments. Interior eddies
// advect downwind while the boundary fades to zero on all four sides.
float STWispMask(float2 q, float seed, float life)
{
	float x = q.x;
	float phase = frac(seed * 97.13) * 6.2831853;
	float wave = sin(x * 4.7 + phase - 3.8 * life);
	float curl = sin(x * 8.3 - phase - 5.2 * life);
	float y = q.y - wave * (.09 + .09 * life);
	float width = .38 + .10 * wave + .10 * life - .12 * x;
	float core = saturate(1 - abs(y) / width);
	float thread = saturate(1 - abs(y - .28 - .12 * curl) / .19);
	float tail = saturate(1 - abs(y + .24 + .09 * wave) / .24);
	float fade = (1 - smoothstep(.14, 1, abs(x))) * (1 - smoothstep(.68, 1, abs(q.y)));
	return fade * (.78 * core * core + .32 * thread * thread + .23 * tail * tail) * (.86 + .14 * curl);
}
#endif
