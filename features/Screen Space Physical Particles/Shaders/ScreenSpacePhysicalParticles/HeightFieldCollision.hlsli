#ifndef SSPP_HEIGHT_FIELD_COLLISION_INCLUDED
#define SSPP_HEIGHT_FIELD_COLLISION_INCLUDED

#include "Common/Math.hlsli"

// Height textures store world Z, missing texels are < -90000, and texture +Y points along world -Y.
static const float SSPP_MISSING_HEIGHT = -90000.0f;
// Missing texels written by the orthographic capture, far enough below the sentinel above to stay "missing" after filtering.
static const float SSPP_ORTHOGRAPHIC_MISSING_HEIGHT = -100000.0f;
static const float SSPP_HEIGHT_FIELD_CONTACT_EPSILON = EPSILON_CONTACT_PLANE;

int2 SSPP_HeightFieldPixel(float2 worldXY, float2 center, float halfExtent, float texelSize)
{
	return int2(floor(float2(worldXY.x - (center.x - halfExtent),
						  (center.y + halfExtent) - worldXY.y) /
					  texelSize));
}

bool SSPP_LoadHeightFieldTexel(Texture2D<float> heightField, float2 worldXY, float2 center,
	float halfExtent, float texelSize, out float height)
{
	height = SSPP_MISSING_HEIGHT;
	if (halfExtent <= 0.0f || texelSize <= 0.0f)
		return false;
	uint2 dimensions;
	heightField.GetDimensions(dimensions.x, dimensions.y);
	if (any(dimensions == 0u))
		return false;
	int2 pixel = SSPP_HeightFieldPixel(worldXY, center, halfExtent, texelSize);
	if (any(pixel < 0) || any(pixel >= int2(dimensions)))
		return false;
	height = heightField.Load(int3(pixel, 0));
	return isfinite(height) && height > SSPP_MISSING_HEIGHT;
}

float SSPP_LimitedHeightFieldSlope(float negativeHeight, float height, float positiveHeight)
{
	if (!isfinite(negativeHeight) || !isfinite(positiveHeight) ||
		negativeHeight <= SSPP_MISSING_HEIGHT || positiveHeight <= SSPP_MISSING_HEIGHT)
		return 0.0f;
	float negativeSlope = height - negativeHeight;
	float positiveSlope = positiveHeight - height;
	if (negativeSlope > 0.0f && positiveSlope > 0.0f)
		return min(negativeSlope, positiveSlope);
	if (negativeSlope < 0.0f && positiveSlope < 0.0f)
		return max(negativeSlope, positiveSlope);
	return 0.0f;
}

bool SSPP_HeightFieldSlopeSupports(float edgeSlope, float supportSlope)
{
	return edgeSlope > 0.0f ? supportSlope >= edgeSlope :
	                          (edgeSlope < 0.0f && supportSlope <= edgeSlope);
}

float SSPP_SupportedHeightFieldSlope(
	Texture2D<float> heightField,
	int2 pixel,
	int2 axis,
	int2 maximum,
	float negativeHeight,
	float height,
	float positiveHeight,
	float offset)
{
	float limited = SSPP_LimitedHeightFieldSlope(negativeHeight, height, positiveHeight);
	if (offset == 0.0f)
		return limited;
	bool positive = offset > 0.0f;
	float edgeHeight = positive ? positiveHeight : negativeHeight;
	if (!isfinite(edgeHeight) || edgeHeight <= SSPP_MISSING_HEIGHT)
		return limited;
	float edgeSlope = positive ? edgeHeight - height : height - edgeHeight;
	if (edgeSlope == 0.0f)
		return 0.0f;
	float oppositeHeight = positive ? negativeHeight : positiveHeight;
	float oppositeSlope = positive ? height - oppositeHeight : oppositeHeight - height;
	if (isfinite(oppositeHeight) && oppositeHeight > SSPP_MISSING_HEIGHT &&
		SSPP_HeightFieldSlopeSupports(edgeSlope, oppositeSlope))
		return edgeSlope;
	int2 beyondPixel = pixel + axis * (positive ? 2 : -2);
	if (any(beyondPixel < 0) || any(beyondPixel > maximum))
		return limited;
	float beyondHeight = heightField.Load(int3(beyondPixel, 0));
	float beyondSlope = positive ? beyondHeight - edgeHeight : edgeHeight - beyondHeight;
	return isfinite(beyondHeight) && beyondHeight > SSPP_MISSING_HEIGHT &&
	               SSPP_HeightFieldSlopeSupports(edgeSlope, beyondSlope) ?
	           edgeSlope :
	           limited;
}

bool SSPP_LoadHeightFieldPlane(
	Texture2D<float> heightField,
	float2 texelPosition,
	uint2 dimensions,
	out float surfaceHeight,
	out float2 slope,
	out float centerHeight)
{
	surfaceHeight = 0.0f;
	slope = 0.0f;
	centerHeight = 0.0f;
	if (any(dimensions < 3u))
		return false;
	int2 pixel = int2(floor(texelPosition + 0.5f));
	if (any(pixel < 0) || any(pixel >= int2(dimensions)))
		return false;
	float height = heightField.Load(int3(pixel, 0));
	centerHeight = height;
	if (!isfinite(height) || height <= SSPP_MISSING_HEIGHT)
		return false;
	int2 maximum = int2(dimensions) - 1;
	float left = heightField.Load(int3(pixel.x == 0 ? 2 : pixel.x - 1, pixel.y, 0));
	float right = heightField.Load(int3(pixel.x == maximum.x ? maximum.x - 2 : pixel.x + 1, pixel.y, 0));
	float top = heightField.Load(int3(pixel.x, pixel.y == 0 ? 2 : pixel.y - 1, 0));
	float bottom = heightField.Load(int3(pixel.x, pixel.y == maximum.y ? maximum.y - 2 : pixel.y + 1, 0));
	float2 offset = texelPosition - float2(pixel);
	slope.x = pixel.x == 0 ? SSPP_LimitedHeightFieldSlope(height, right, left) :
	                         (pixel.x == maximum.x ? SSPP_LimitedHeightFieldSlope(right, left, height) :
													 SSPP_SupportedHeightFieldSlope(heightField, pixel, int2(1, 0), maximum,
														 left, height, right, offset.x));
	slope.y = pixel.y == 0 ? SSPP_LimitedHeightFieldSlope(height, bottom, top) :
	                         (pixel.y == maximum.y ? SSPP_LimitedHeightFieldSlope(bottom, top, height) :
													 SSPP_SupportedHeightFieldSlope(heightField, pixel, int2(0, 1), maximum,
														 top, height, bottom, offset.y));
	surfaceHeight = height + dot(slope, offset);
	return true;
}

bool SSPP_LoadHeightFieldPlaneCached(Texture2D<float> heightField, float2 texelPosition,
	uint2 dimensions, float2 cachedPosition, float cachedHeight, float2 cachedSlope,
	out float surfaceHeight, out float2 slope)
{
	float2 pixel = floor(texelPosition + .5f), cachedPixel = floor(cachedPosition + .5f);
	float2 offset = texelPosition - pixel;
	if (all(pixel == cachedPixel) && all(sign(offset) == sign(cachedPosition - cachedPixel))) {
		slope = cachedSlope;
		surfaceHeight = cachedHeight + dot(slope, offset);
		return true;
	}
	float centerHeight;
	return SSPP_LoadHeightFieldPlane(heightField, texelPosition, dimensions, surfaceHeight, slope, centerHeight);
}

bool SSPP_SampleHeightFieldPlane(
	Texture2D<float> heightField,
	uint available,
	float2 center,
	float halfExtent,
	float texelSize,
	float2 worldXY,
	out float surfaceHeight,
	out float2 texelPosition,
	out uint2 dimensions,
	out float2 slope,
	out float centerHeight)
{
	surfaceHeight = 0.0f;
	texelPosition = 0.0f;
	dimensions = 0u;
	slope = 0.0f;
	centerHeight = 0.0f;
	if (available == 0u || halfExtent <= 0.0f || texelSize <= 0.0f)
		return false;

	uint width, height;
	heightField.GetDimensions(width, height);
	if (width < 3u || height < 3u)
		return false;
	dimensions = uint2(width, height);

	texelPosition = float2(
		(worldXY.x - (center.x - halfExtent)) / texelSize - 0.5f,
		((center.y + halfExtent) - worldXY.y) / texelSize - 0.5f);
	return SSPP_LoadHeightFieldPlane(heightField, texelPosition, dimensions, surfaceHeight, slope, centerHeight);
}

bool SSPP_SampleHeightFieldPlane(Texture2D<float> heightField, uint available, float2 center,
	float halfExtent, float texelSize, float2 worldXY, out float surfaceHeight,
	out float2 texelPosition, out uint2 dimensions, out float2 slope)
{
	float centerHeight;
	return SSPP_SampleHeightFieldPlane(heightField, available, center, halfExtent, texelSize,
		worldXY, surfaceHeight, texelPosition, dimensions, slope, centerHeight);
}

bool SSPP_SampleHeightFieldValue(
	Texture2D<float> heightField,
	uint available,
	float2 center,
	float halfExtent,
	float texelSize,
	float2 worldXY,
	out float surfaceHeight,
	out float2 texelPosition,
	out uint2 dimensions)
{
	float2 slope;
	return SSPP_SampleHeightFieldPlane(heightField, available, center, halfExtent,
		texelSize, worldXY, surfaceHeight, texelPosition, dimensions, slope);
}

bool SSPP_SampleHeightField(
	Texture2D<float> heightField,
	uint available,
	float2 center,
	float halfExtent,
	float texelSize,
	float minimumNormalZ,
	float2 worldXY,
	out float3 surfacePosition,
	out float3 surfaceNormal)
{
	surfacePosition = float3(worldXY, 0.0f);
	surfaceNormal = float3(0.0f, 0.0f, 1.0f);
	float surfaceHeight;
	float2 texelPosition;
	uint2 dimensions;
	float2 slope;
	if (!SSPP_SampleHeightFieldPlane(
			heightField,
			available,
			center,
			halfExtent,
			texelSize,
			worldXY,
			surfaceHeight,
			texelPosition,
			dimensions,
			slope))
		return false;
	surfacePosition.z = surfaceHeight;
	surfaceNormal = normalize(float3(-slope.x, slope.y, texelSize));
	return surfaceNormal.z >= minimumNormalZ;
}

bool SSPP_SweepHeightField(
	Texture2D<float> heightField,
	uint available,
	float2 center,
	float halfExtent,
	float texelSize,
	float minimumNormalZ,
	float collisionBias,
	float3 startPosition,
	float3 endPosition,
	out float3 hitPosition,
	out float3 hitNormal)
{
	hitPosition = endPosition;
	hitNormal = float3(0.0f, 0.0f, 1.0f);
	float endHeight;
	float2 endTexelPosition;
	uint2 endDimensions;
	float2 endSlope;
	float endCenterHeight;
	if (!SSPP_SampleHeightFieldPlane(
			heightField,
			available,
			center,
			halfExtent,
			texelSize,
			endPosition.xy,
			endHeight,
			endTexelPosition,
			endDimensions,
			endSlope,
			endCenterHeight))
		return false;
	float endBottom = endPosition.z - collisionBias;
	float endDistance = endBottom - endHeight;
	if (endDistance > SSPP_HEIGHT_FIELD_CONTACT_EPSILON)
		return false;
	float startBottom = startPosition.z - collisionBias;

	float startHeight;
	float2 startTexelPosition = float2(
		(startPosition.x - (center.x - halfExtent)) / texelSize - .5f,
		((center.y + halfExtent) - startPosition.y) / texelSize - .5f);
	float2 startSlope;
	if (!SSPP_LoadHeightFieldPlaneCached(heightField, startTexelPosition, endDimensions,
			endTexelPosition, endCenterHeight, endSlope, startHeight, startSlope))
		return false;

	float startDistance = startBottom - startHeight;
	if (startDistance < -SSPP_HEIGHT_FIELD_CONTACT_EPSILON ||
		startDistance - endDistance <= EPSILON_SWEEP_DISTANCE)
		return false;

	float startT = 0.0f, endT = 1.0f;
	float planeT = endT;
	float planeDistance = endDistance;
	float2 planeSlope = endSlope;
	float3 segment = endPosition - startPosition;
	float2 segmentTexels = float2(segment.x, -segment.y) / texelSize;
	[loop] for (uint iteration = 0u; iteration < 4u; ++iteration)
	{
		float hitT = lerp(startT, endT, saturate(startDistance / (startDistance - endDistance)));
		float planeDerivative = segment.z - dot(planeSlope, segmentTexels);
		if (planeDerivative < -EPSILON_SWEEP_DISTANCE) {
			float predictedT = planeT - planeDistance / planeDerivative;
			if (predictedT >= startT && predictedT <= endT)
				hitT = predictedT;
		}
		float3 particlePosition = lerp(startPosition, endPosition, hitT);
		float height;
		float2 texelPosition = float2(
			(particlePosition.x - (center.x - halfExtent)) / texelSize - .5f,
			((center.y + halfExtent) - particlePosition.y) / texelSize - .5f);
		float2 slope;
		if (!SSPP_LoadHeightFieldPlaneCached(heightField, texelPosition, endDimensions,
				endTexelPosition, endCenterHeight, endSlope, height, slope))
			return false;
		float clearance = particlePosition.z - collisionBias - height;
		if (abs(clearance) <= SSPP_HEIGHT_FIELD_CONTACT_EPSILON) {
			hitPosition = float3(particlePosition.xy, height);
			hitNormal = normalize(float3(-slope.x, slope.y, texelSize));
			return hitNormal.z >= minimumNormalZ;
		}
		planeT = hitT;
		planeDistance = clearance;
		planeSlope = slope;
		if (clearance > 0.0f) {
			startT = hitT;
			startDistance = clearance;
		} else {
			endT = hitT;
			endDistance = clearance;
		}
	}
	return false;
}

#endif
