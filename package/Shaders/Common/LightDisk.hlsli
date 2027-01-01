#ifndef LIGHT_DISK_HLSLI
#define LIGHT_DISK_HLSLI

#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"

namespace LightDisk
{
	// Sin/cos of the emitter's angular radius. Point lights keep a zero sine.
	float2 DirectionalSource()
	{
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			return SharedData::physSkyData.dirLightDiskSinCos.xy;
#endif
		return float2(0.0, 1.0);
	}

	// Lambert irradiance of a spherical cap, normalized by pi sin^2(radius).
	// Lagarde and de Rousiers, Moving Frostbite to Physically Based Rendering (2014).
	float DiffuseCosine(float cosine, float2 disk)
	{
		const float sinSquared = disk.x * disk.x;
		if (sinSquared <= 0.0 || cosine * cosine >= sinSquared)
			return saturate(cosine);
		const float sine = sqrt(saturate(1.0 - cosine * cosine));
		const float cotRadius = disk.y / max(disk.x, EPSILON_DIVISION);
		const float boundary = clamp(-cotRadius * cosine / sine, -1.0, 1.0);
		const float tangent = sine * sqrt(saturate(1.0 - boundary * boundary));
		const float z = tangent / max(cotRadius, EPSILON_DIVISION);
		const float zSquared = z * z;
		// Factor atan(z) - z before division by the disc area. Direct subtraction
		// loses the entire small-disc terminator in shader-model-5 arithmetic.
		float remainder;
		if (z < 0.5) {
			float polynomial = 1.0 / 21.0;
			polynomial = 1.0 / 19.0 - zSquared * polynomial;
			polynomial = 1.0 / 17.0 - zSquared * polynomial;
			polynomial = 1.0 / 15.0 - zSquared * polynomial;
			polynomial = 1.0 / 13.0 - zSquared * polynomial;
			polynomial = 1.0 / 11.0 - zSquared * polynomial;
			polynomial = 1.0 / 9.0 - zSquared * polynomial;
			polynomial = 1.0 / 7.0 - zSquared * polynomial;
			polynomial = 1.0 / 5.0 - zSquared * polynomial;
			polynomial = 1.0 / 3.0 - zSquared * polynomial;
			remainder = -z * zSquared * polynomial;
		} else {
			remainder = atan(z) - z;
		}
		return max(0.0, (cosine * acos(boundary) + z + remainder / max(sinSquared, EPSILON_LENGTH_SQ)) / Math::PI);
	}

	float MeanCosine(float cosine, float2 disk)
	{
		return disk.x > 0.0 ? cosine * (0.5 * (1.0 + disk.y)) : cosine;
	}

	float MeanAbsCosine(float cosine, float2 disk)
	{
		return MeanCosine(2.0 * DiffuseCosine(cosine, disk) - cosine, disk);
	}

	float CosineVariance(float cosine, float2 disk)
	{
		if (disk.x <= 0.0)
			return 0.0;
		const float height = disk.x * disk.x / (1.0 + disk.y);  // Of the cap: 1 - disk.y, of which a small disk keeps no digits.
		return height * lerp((2.0 + disk.y) / 6.0, height / 12.0, saturate(cosine * cosine));
	}

	// Positive part of a linear function averaged over the projection of a uniform disk.
	float PositivePart(float center, float halfWidth)
	{
		if (abs(center) >= halfWidth)
			return max(center, 0.0);
		const float x = center / halfWidth;
		const float x2 = x * x;
		return mad(center, acos(-x), halfWidth * mad(x2, 1.0 / 3.0, 2.0 / 3.0) * sqrt(saturate(1.0 - x2))) * Math::INV_PI;
	}

	// Match the first two moments of the spherical cap for a clamped, biased cosine.
	/// @param unwrapped DiffuseCosine of the same, for a bias of 0.
	float WrappedCosine(float cosine, float bias, float scale, float2 disk, float unwrapped)
	{
		if (disk.x <= 0.0)
			return saturate((cosine + bias) * scale);
		if (bias == 0.0 && scale == 1.0)
			return unwrapped;
		const float center = (MeanCosine(cosine, disk) + bias) * scale;
		const float halfWidth = 2.0 * sqrt(CosineVariance(cosine, disk)) * scale;
		return saturate(PositivePart(center, halfWidth) - PositivePart(center - 1.0, halfWidth));
	}

	float WrappedCosine(float cosine, float bias, float scale, float2 disk)
	{
		float unwrapped = 0.0;
		[branch] if (bias == 0.0 && scale == 1.0)
			unwrapped = DiffuseCosine(cosine, disk);
		return WrappedCosine(cosine, bias, scale, disk, unwrapped);
	}

	// Three symmetric samples approximate the projected cosine from its mean and variance.
	float3 CosineSamples(float cosine, float2 disk)
	{
		const float mean = MeanCosine(cosine, disk);
		const float offset = sqrt(2.0 * CosineVariance(cosine, disk));
		return clamp(mean + float3(-offset, 0.0, offset), -1.0, 1.0);
	}

	// Four equal-weight directions at the mean solid-angle radius of a uniform cap.
	void QuadratureAxes(float3 light, float2 disk, out float3 center, out float3 x, out float3 y)
	{
		const float mean = 0.5 * (1.0 + disk.y);
		const float spread = disk.x * sqrt((1.0 + mean) / (2.0 * (1.0 + disk.y)));
		center = light * mean;
		x = spread * normalize(cross(abs(light.z) < 0.99 ? float3(0, 0, 1) : float3(0, 1, 0), light));
		y = cross(light, x);
	}

	// How far a half vector turns over the light: its share of the light's squared radius.
	float HalfwaySpread(float VdotH, float2 disk)
	{
		return disk.x * disk.x * mad(rcp(max(VdotH * VdotH, EPSILON_DIVISION_COARSE)), 0.125, 0.125);
	}

	// The mean of a cosine power over a light is one of a wider lobe: the squared widths of both add. At its peak that of a round light is (1 - exp(-2 wider)) / (2 wider).
	float PowerMean(float cosine, float exponent, float spread)
	{
		const float wider = exponent * 0.25 * spread;
		// Where the light reaches past the lobe's horizon only its part above counts: how much that is, and its middle.
		const float width = min(sqrt(spread), 1.0);
		const float above = saturate(max(cosine, 0.5 * (cosine + width)));
		const float lobe = exponent > 0.0 ? saturate(above / max(width, EPSILON_DIVISION)) * pow(above, exponent / (wider + 1.0)) : 1.0;
		return lobe / (wider * wider / 3.0 + wider + 1.0);
	}

	float PhongCosine(float3 axis, float3 light, float exponent, float2 disk)
	{
		return PowerMean(dot(axis, light), exponent, disk.x * disk.x);
	}

	// The mean of GGX over a light as a share of its value at the light's middle. Over the half vector's slopes GGX is
	// 1 / (1 + slope^2)^2, whose mean over a round spot has a closed form.
	float GGXNormalization(float roughness, float NdotH, float VdotH, float2 disk)
	{
		const float spread = HalfwaySpread(VdotH, disk);
		float share = 1.0;
		[branch] if (spread > 0.0)
		{
			const float gloss = roughness * roughness;
			const float cosine2 = NdotH * NdotH;
			const float width2 = max(gloss * gloss, EPSILON_DIVISION_FINE) * max(cosine2, spread);  // Where the light reaches past the horizon of the half vectors they do not get steeper any more.
			const float full = width2 - cosine2 + 1.0;
			const float kept = full - spread;
			const float both = 4.0 * spread * width2;
			const float root = sqrt(kept * kept + both);
			share = 2.0 * full * full / (root * (kept > 0.0 ? root + kept : both / (root - kept)));
		}
		return share;
	}
}

#endif
