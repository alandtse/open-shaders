#ifndef SSPP_NATIVE_PARTICLE_ATLAS_INCLUDED
#define SSPP_NATIVE_PARTICLE_ATLAS_INCLUDED

uint NativeAtlasFrame(uint enabled, uint endFrame, uint atlasAlpha, uint atlasState, float normalizedAge)
{
	uint frame = atlasAlpha & 255u;
	if (enabled == 0)
		return frame;
	uint step = (uint)(saturate(normalizedAge) * (atlasAlpha >> 16));
	uint lastStep = atlasState & 65535u;
	uint advanced = max(step, lastStep) - lastStep;
	uint firstWrap = frame <= endFrame ? endFrame - frame + 1 : 1;
	if (advanced < firstWrap)
		return frame + advanced;
	uint loop = min((atlasState >> 16) & 255u, endFrame);
	return loop + (advanced - firstWrap) % (endFrame - loop + 1);
}

#endif
