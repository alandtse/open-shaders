#ifndef ILLUMINATION_RECEIVER_HLSLI
#define ILLUMINATION_RECEIVER_HLSLI

namespace IlluminationReceiver
{
	static const float kMinSeparation = 0.75f;
	static const float kRelativeSeparation = 0.003f;
	static const float kSpatialTolerance = 0.006f;
	static const float kMaxSeparation = 12.0f;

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
