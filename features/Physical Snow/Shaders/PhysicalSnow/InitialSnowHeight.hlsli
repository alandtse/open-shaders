// Same thresholds and wrapped noise as SDInitialBlanketHeight. Single exit for FXC.
float STInitialHeight(float coverage, float potential, float2 cellPosition)
{
	static const float octaveRatio = 0.5;
	static const float coarseAmplitude = 0.5 / (1.0 + octaveRatio);
	static const float fineAmplitude = coarseAmplitude * octaveRatio;
	static const float minThreshold = fineAmplitude;
	static const float maxThreshold = 1.0 - fineAmplitude;
	float result = 0.0;
	if (potential > 0 && coverage > minThreshold) {
		if (coverage >= 1.0)
			result = potential;
		else {
			// cellPosition must be wrapped to the blanket grid, or the hole pattern jumps.
			const float coarse = 2.0 * SDBlanketNoise(cellPosition * octaveRatio, (BLANKET_TEXELS / 2) - 1) - 1.0;
			const float coarseThreshold = 0.5 + coarseAmplitude * coarse;
			const float low = clamp(coarseThreshold - fineAmplitude, minThreshold, maxThreshold);
			const float high = clamp(coarseThreshold + fineAmplitude, minThreshold, maxThreshold);
			if (coverage > low) {
				if (coverage >= min(high + coarseAmplitude, 1.0))
					result = potential;
				else {
					const float2 warped = cellPosition + octaveRatio * (1.0 + coarse * float2(1.0, -1.0));
					const float fine = 2.0 * SDBlanketNoise(warped, BLANKET_TEXELS - 1) - 1.0;
					const float threshold = clamp(coarseThreshold + fineAmplitude * fine, minThreshold, maxThreshold);
					result = potential * smoothstep(threshold, min(threshold + coarseAmplitude, 1.0), coverage);
				}
			}
		}
	}
	return result;
}
