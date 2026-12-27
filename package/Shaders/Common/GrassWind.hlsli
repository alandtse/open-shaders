#ifndef __GRASS_WIND_DEPENDENCY_HLSL__
#define __GRASS_WIND_DEPENDENCY_HLSL__

#include "Common/Math.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/WindConstants.hlsli"

namespace GrassWind
{
	static const float FlutterDisplacementRatio = 0.25f;

	float CalculateFlutterWave(float phase)
	{
		float windAngle = 0.4 * phase;
		float windAngleSin, windAngleCos;
		sincos(windAngle, windAngleSin, windAngleCos);

		float windTmp3 = 0.2 * cos(Math::PI * windAngleCos);
		float windTmp1 = sin(Math::PI * windAngleSin);
		float windTmp2 = sin(Math::TAU * windAngleSin);
		return (windTmp1 + windTmp2) * 0.3 + windTmp3;
	}

	float CalculateFlutterWave(float2 instanceCoordinates, float windTimer)
	{
		return CalculateFlutterWave((instanceCoordinates.x + instanceCoordinates.y) * -0.0078125 + windTimer);
	}

	// The flutter wave with a random length and height: slow sines with unrelated frequencies warp the phase and vary the height.
	// Every sine here repeats every 200 pi of the phase, which the CPU wrap relies on (kStormTimerWrap in WindStorm.h).
	float CalculateStormFlutterWave(float phase, float variation)
	{
		// The warp stretches and squeezes the wave locally (wavelength about 0.6x to 2.4x); its slope stays under 0.6, so the
		// phase always rises and the wave never folds back on itself.
		float warpedPhase = phase + variation * 1.1 * (sin(0.23 * phase + 1.3) + 0.5 * sin(0.61 * phase + 4.1));
		float amplitude = 1.0 + variation * (0.4 * sin(0.37 * warpedPhase + 0.7) + 0.3 * sin(0.83 * warpedPhase + 2.9));
		return CalculateFlutterWave(warpedPhase) * amplitude;
	}

	float CalculateStormFlutterWave(float2 instanceCoordinates, float stormTimer, float variation)
	{
		return CalculateStormFlutterWave((instanceCoordinates.x + instanceCoordinates.y) * -0.0078125 + stormTimer, variation);
	}

	float GetWindIntensityOverrideScale()
	{
		return Permutation::OverrideWindIntensity != 0 ? Permutation::WindIntensityOverride : 1.0;
	}

	float3 RotateVector(float3 inputVector, float3 axis, float angle)
	{
		float angleSin, angleCos;
		sincos(angle, angleSin, angleCos);
		return inputVector * angleCos + cross(axis, inputVector) * angleSin +
		       axis * dot(axis, inputVector) * (1.0 - angleCos);
	}

	float3 CalculateVanillaDisplacement(
		float2 instanceCoordinates, float tipWeight, float3 windVector, float windTimer, float windIntensityScale)
	{
		float windPower = windVector.z * windIntensityScale *
		                  (CalculateFlutterWave(instanceCoordinates, windTimer) * (0.5 * (flutterWeight * flutterWeight)));

		return float3(windVector.xy, 0) * windPower;
	}

	float3 CalculateFlutterDisplacement(
		float tipWeight, float bladeReach, float3 bendAxis, float flutter)
	{
		float axisLength = length(bendAxis.xy);
		if (axisLength <= EPSILON_WIND_RESPONSE)
			return 0.0f.xxx;
		float3 flutterDirection = cross(bendAxis / axisLength, float3(0.0f, 0.0f, 1.0f));
		float weight = saturate(tipWeight);
		float flutterDrive = flutter * (weight * weight);
		float windPower = bladeReach * FlutterDisplacementRatio * flutterDrive;
		return flutterDirection * windPower;
	}

	/** @brief Deforms a grass vertex from an already-resolved rigid bend. */
	float3 CalculateAmbientDisplacement(
		float tipWeight, float modelHeight, float instanceBaseHeight, float3 bendAxis,
		float rigidBendAngle, float rigidCompression, out float bendAngle)
	{
		float deformationWeight = saturate(tipWeight);
		bendAngle = rigidBendAngle * deformationWeight;
		float compression = saturate(rigidCompression * deformationWeight);

		float3 relativePosition = float3(0.0, 0.0, max(modelHeight - instanceBaseHeight, 0.0));
		float3 deformedPosition = RotateVector(relativePosition, bendAxis, bendAngle);
		deformedPosition.z *= 1.0 - compression;
		return deformedPosition - relativePosition;
	}

	float3 ApplyResponse(float tipWeight, float flutterWeight, float3 wind, float modelHeight, float rootHeight, float bladeReach,
		float4 response, float flutter, out float3 bendAxis, out float bendAngle)
	{
		bendAxis = float3(response.xy, 0.0);
		float3 displacement = 0.0f.xxx;
		if (Permutation::EnableGrassWindSpringBend != 0u) {
			displacement = CalculateAmbientDisplacement(
				tipWeight, modelHeight, rootHeight, bendAxis, response.z, response.w, bendAngle);
		} else {
			bendAngle = 0.0f;
		}
		if (Permutation::EnableAmbientGrassWind != 0 && response.w >= 0.0f) {
			float3 flutterDisplacement = CalculateFlutterDisplacement(
				flutterWeight, bladeReach, bendAxis, flutter);
			return displacement + RotateVector(flutterDisplacement, bendAxis, bendAngle);
		}
		float3 vanillaDisplacement = float3(wind.xy, 0.0) *
		                             (wind.z * flutter * (0.5 * flutterWeight * flutterWeight));
		return displacement + RotateVector(vanillaDisplacement, bendAxis, bendAngle);
	}
}

#endif  // __GRASS_WIND_DEPENDENCY_HLSL__
