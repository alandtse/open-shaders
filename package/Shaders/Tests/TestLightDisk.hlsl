// HLSL Unit Tests for Common/LightDisk.hlsli
#include "/Shaders/Common/BRDF.hlsli"
#include "/Shaders/Common/LightDisk.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

static const uint DiskPlaces = 512;

/// The mean of a lobe around z over the disk of a light, place by place: GGX of a roughness, or below 0 a cosine power.
float SumLobe(float3 view, float3 light, float2 disk, float gloss)
{
	float3 center, x, y;
	LightDisk::QuadratureAxes(light, disk, center, x, y);
	x = normalize(x);
	y = normalize(y);
	float sum = 0.0;
	[loop] for (uint i = 0; i < DiskPlaces; ++i)
	{
		const float cosine = lerp(disk.y, 1.0, (i + 0.5) / DiskPlaces);
		const float sine = sqrt(1.0 - cosine * cosine);
		const float3 way = light * cosine + (x * cos(i * 2.399963) + y * sin(i * 2.399963)) * sine;
		const float facing = saturate(normalize(view + way).z);
		sum += gloss < 0.0 ? pow(facing, -gloss) : BRDF::D_GGX(gloss, facing);
	}
	return sum / DiskPlaces;
}

/// The lobe as the shaders take it, with the half vector that far from the normal.
float GetLobe(float3 light, float2 disk, float gloss, float slope, out float3 view)
{
	const float3 halfway = normalize(float3(slope * 0.8, slope * -0.6, 1.0));
	view = 2.0 * dot(light, halfway) * halfway - light;
	const float VdotH = dot(view, halfway);
	return gloss < 0.0 ? LightDisk::PowerMean(halfway.z, -gloss, LightDisk::HalfwaySpread(VdotH, disk)) :
	                     BRDF::D_GGX(gloss, halfway.z) * LightDisk::GGXNormalization(gloss, halfway.z, VdotH, disk);
}

/// The error at the lobe's peak, a width and three widths beside it, as shares of the peak.
float3 GetMiss(float sine, float gloss, float width)
{
	const float2 disk = float2(sine, sqrt(1.0 - sine * sine));
	const float3 light = normalize(float3(0.4, 0.2, 0.8));
	float3 view;
	const float peak = GetLobe(light, disk, gloss, 0.0, view);
	float3 miss = peak - SumLobe(view, light, disk, gloss);
	miss.y = GetLobe(light, disk, gloss, width, view) - SumLobe(view, light, disk, gloss);
	miss.z = GetLobe(light, disk, gloss, width * 3.0, view) - SumLobe(view, light, disk, gloss);
	return abs(miss) / peak;
}

/// @tags light, disk
[numthreads(1, 1, 1)] void TestSunHighlightIsTheMeanOverItsDisk() {
	ASSERT(IsTrue, all(GetMiss(0.0047, 0.2, 0.04) < 0.05));
	ASSERT(IsTrue, all(GetMiss(0.0047, 0.6, 0.36) < 0.01));
	ASSERT(IsTrue, all(GetMiss(0.0047, -400.0, 0.07) < 0.03));

	// The half vector in the surface's plane, half of the sun above the lobe's horizon.
	const float2 sun = float2(0.0047, sqrt(1.0 - 0.0047 * 0.0047));
	const float3 view = normalize(float3(0.0, 1.0, 0.001));
	const float3 light = normalize(float3(1.0, 0.0, -0.001));
	const float spread = LightDisk::HalfwaySpread(dot(view, normalize(view + light)), sun);
	ASSERT(IsTrue, abs(LightDisk::PowerMean(0.0, 0.1, spread) - SumLobe(view, light, sun, -0.1)) < 0.03);
}

	/// @tags light, disk
	[numthreads(1, 1, 1)] void TestWideLightsHighlightIsTheMeanOverItsDisk()
{
	ASSERT(IsTrue, all(GetMiss(0.05, 0.2, 0.04) < 0.15));
	ASSERT(IsTrue, all(GetMiss(0.05, 0.6, 0.36) < 0.05));
	ASSERT(IsTrue, all(GetMiss(0.05, -400.0, 0.07) < 0.15));
	ASSERT(IsTrue, LightDisk::PowerMean(0.5, 0.0, LightDisk::HalfwaySpread(0.001, float2(0.05, sqrt(1.0 - 0.05 * 0.05)))) == 1.0);
}

/// @tags light, disk
[numthreads(1, 1, 1)] void TestLightWithoutASizeIsAPoint() {
	const float2 none = float2(0.0, 1.0);
	bool isSame = true;
	[loop] for (uint i = 1; i < 32; ++i)
	{
		const float cosine = i / 32.0;
		isSame = isSame && LightDisk::GGXNormalization(0.3, cosine, 0.7, none) == 1.0;
		isSame = isSame && abs(LightDisk::PowerMean(cosine, 30.0, 0.0) - pow(cosine, 30.0)) < 1e-5;
	}
	isSame = isSame && LightDisk::PowerMean(0.0, 0.1, 0.0) == 0.0;
	ASSERT(IsTrue, isSame);
}

	/// @tags light, disk
	[numthreads(1, 1, 1)] void TestDiskNeverGivesNoNumber()
{
	bool isFinite = true;
	[loop] for (uint i = 0; i < 256; ++i)
	{
		const float angle = 0.006 * (i % 16) * (i % 16);
		const float2 disk = float2(sin(angle), cos(angle));
		const float NdotH = (i / 16 % 4) / 3.0;
		const float VdotH = (i / 64) / 3.0;
		const float share = LightDisk::GGXNormalization((i % 5) / 4.0, NdotH, VdotH, disk);
		const float power = LightDisk::PowerMean(NdotH, (i % 7) * 60.0, LightDisk::HalfwaySpread(VdotH, disk));
		isFinite = isFinite && isfinite(share) && isfinite(power) && share >= 0.0 && power >= 0.0 && power <= 1.0;
	}
	ASSERT(IsTrue, isFinite);
}
