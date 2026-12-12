#ifndef SCREEN_SPACE_PHYSICAL_PARTICLES_CULLING_INCLUDED
#define SCREEN_SPACE_PHYSICAL_PARTICLES_CULLING_INCLUDED

bool SSPPSphereOutsidePlane(float4 plane, float3 center, float radiusSquared)
{
	float distance = dot(plane.xyz, center) + plane.w;
	return distance < 0.0f &&
	       distance * distance > radiusSquared * dot(plane.xyz, plane.xyz);
}

bool IsSphereVisibleEye(float3 worldPosition, float radius, uint eyeIndex)
{
	float3 center = worldPosition - FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
	float4 row0 = FrameBuffer::CameraViewProj[eyeIndex][0];
	float4 row1 = FrameBuffer::CameraViewProj[eyeIndex][1];
	float4 row2 = FrameBuffer::CameraViewProj[eyeIndex][2];
	float4 row3 = FrameBuffer::CameraViewProj[eyeIndex][3];
	float radiusSquared = radius * radius;
	return !SSPPSphereOutsidePlane(row3 + row0, center, radiusSquared) &&
	       !SSPPSphereOutsidePlane(row3 - row0, center, radiusSquared) &&
	       !SSPPSphereOutsidePlane(row3 + row1, center, radiusSquared) &&
	       !SSPPSphereOutsidePlane(row3 - row1, center, radiusSquared) &&
	       !SSPPSphereOutsidePlane(row2, center, radiusSquared) &&
	       !SSPPSphereOutsidePlane(row3 - row2, center, radiusSquared);
}

bool IsSphereVisible(float3 worldPosition, float radius)
{
#if defined(VR)
	return IsSphereVisibleEye(worldPosition, radius, 0u) ||
	       IsSphereVisibleEye(worldPosition, radius, 1u);
#else
	return IsSphereVisibleEye(worldPosition, radius, 0u);
#endif
}

#endif
