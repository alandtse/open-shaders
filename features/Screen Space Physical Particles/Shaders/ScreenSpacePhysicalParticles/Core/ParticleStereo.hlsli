#ifndef SCREEN_SPACE_PHYSICAL_PARTICLES_STEREO_INCLUDED
#define SCREEN_SPACE_PHYSICAL_PARTICLES_STEREO_INCLUDED

#if defined(VR)
static const uint SSPPEyeCount = 2u;
#else
static const uint SSPPEyeCount = 1u;
#endif

#if defined(VSHADER) || defined(GSHADER)
#	include "Common/VR.hlsli"

void SSPPUnpackInstance(uint instanceID, out uint localIndex, out uint eyeIndex)
{
	localIndex = instanceID / SSPPEyeCount;
	eyeIndex = instanceID % SSPPEyeCount;
}

Stereo::VR_OUTPUT SSPPStereoVSOutput(float4 clipPos, uint eyeIndex)
{
#	if defined(VR)
	return Stereo::GetVRVSOutput(clipPos, eyeIndex);
#	else
	Stereo::VR_OUTPUT output;
	output.VRPosition = clipPos;
	output.ClipDistance = 0.0f;
	output.CullDistance = 0.0f;
	return output;
#	endif
}
#endif

#endif
