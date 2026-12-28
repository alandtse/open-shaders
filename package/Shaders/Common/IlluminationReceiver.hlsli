#ifndef ILLUMINATION_RECEIVER_HLSLI
#define ILLUMINATION_RECEIVER_HLSLI
#include "Common/Math.hlsli"

namespace IlluminationReceiver
{
	static const float kMinSeparation = 0.75f;
	static const float kRelativeSeparation = 0.003f;
	static const float kSpatialTolerance = 0.006f;
	static const float kMaxSeparation = 12.0f;

	struct FilterSettings
	{
		float spatialStrength;
		float historyWeight;
		float normalAgreement;
		float depthTolerance;
		uint historyFrames;
		float edgeStrength;
		uint2 padding;
	};

	float HistoryBlend(FilterSettings settings, uint age)
	{
		static const float kMaxFeedback = 0.95f;
		const float weight = min(age, settings.historyFrames) * settings.historyWeight;
		return min(kMaxFeedback, weight / max(EPSILON_DIVISION, 1 - settings.historyWeight + weight));
	}

	float Window(float distanceToEye, float tolerance)
	{
		return clamp(distanceToEye * tolerance, kMinSeparation, kMaxSeparation);
	}

	bool Matches(float distanceToEye, float primary)
	{
		return distanceToEye > 0 && primary > 0 &&
		       abs(distanceToEye - primary) <= Window(distanceToEye, kRelativeSeparation);
	}
}
#endif
