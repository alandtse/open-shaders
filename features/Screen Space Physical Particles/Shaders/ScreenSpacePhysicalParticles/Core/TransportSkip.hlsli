// Only the first downward impact of a small fraction of hard grains can skip.
bool STSkip(float seed, float normalZ, float approach, float previousContact)
{
	return seed < .95 && frac(seed * 83.73) < .085 && normalZ > .82 && approach > 12 && previousContact != -8;
}
float3 STRebound(float3 v, float3 n)
{
	float inward = dot(v, n);
	return (v - inward * n) * .54 + n * clamp(-inward * .26, 6, 20);
}
