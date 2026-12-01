#ifndef NRD_EYE_HLSLI
#define NRD_EYE_HLSLI
// Matches NRDRendering::BindEye and NRDPolicy::kEyeConstantSlot.
cbuffer NRDEyeCB : register(b3)
{
	uint NRDEye;
	uint NRDEyeOffsetX;
	uint NRDActiveWidth;
	uint NRDActiveHeight;
};
#define NRD_THREAD_GROUP_SIZE 8
#endif
