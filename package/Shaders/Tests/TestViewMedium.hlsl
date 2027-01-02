// HLSL Unit Tests for Common/ViewMedium.hlsli
#define COMPUTESHADER
#define MEDIUM_REMOVE_FRONT
#include "/Shaders/Common/SharedData.hlsli"

// Namespace statics let the GPU tests supply settings without binding the game's constant buffers.
namespace SharedData
{
	static LinearLightingSettings linearLightingSettings = (LinearLightingSettings)0;
	static CSUtilitySettings csUtilitySettings = (CSUtilitySettings)0;
}

// DXC rejects the unused PreExposure namespace alongside the SharedData field.
#define COMMON_PRE_EXPOSURE_HLSLI
#include "/Shaders/Common/ColorManagement.hlsli"
#include "/Shaders/Common/ViewMedium.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

namespace TestConstants
{
	static const float TOLERANCE = 1e-5f;
}

ViewAtmosphere::Medium MakeMedium(float3 transmittance, float3 luminance)
{
	ViewAtmosphere::Medium medium;
	medium.transmittance = transmittance;
	medium.luminance = luminance;
	return medium;
}

/** @brief The medium of a whole ray whose front part lies before its back part. */
ViewAtmosphere::Medium Join(ViewAtmosphere::Medium front, ViewAtmosphere::Medium back)
{
	return MakeMedium(front.transmittance * back.transmittance, front.luminance + front.transmittance * back.luminance);
}

bool IsSame(ViewAtmosphere::Medium a, ViewAtmosphere::Medium b)
{
	return all(abs(a.transmittance - b.transmittance) < TestConstants::TOLERANCE) && all(abs(a.luminance - b.luminance) < TestConstants::TOLERANCE);
}

/// @tags medium, atmosphere
[numthreads(1, 1, 1)] void TestRemoveFrontLeavesTheBackPart() {
	const ViewAtmosphere::Medium front = MakeMedium(float3(0.8f, 0.7f, 0.6f), float3(0.1f, 0.2f, 0.3f));
	const ViewAtmosphere::Medium back = MakeMedium(float3(0.5f, 0.4f, 0.9f), float3(0.3f, 0.1f, 0.05f));
	ASSERT(IsTrue, IsSame(ViewMedium::RemoveFront(Join(front, back), front), back));
}

	/// @tags medium, atmosphere
	[numthreads(1, 1, 1)] void TestRemoveFrontAtTheEndsOfTheRay()
{
	const ViewAtmosphere::Medium whole = MakeMedium(float3(0.8f, 0.7f, 0.6f), float3(0.1f, 0.2f, 0.3f));
	ASSERT(IsTrue, IsSame(ViewMedium::RemoveFront(whole, ViewAtmosphere::Identity()), whole));
	ASSERT(IsTrue, IsSame(ViewMedium::RemoveFront(whole, whole), ViewAtmosphere::Identity()));
}

/// @tags medium, atmosphere, robustness
[numthreads(1, 1, 1)] void TestRemoveFrontBehindAnOpaqueFront() {
	const ViewAtmosphere::Medium fog = MakeMedium(0.0f, 2.0f);
	ASSERT(IsTrue, IsSame(ViewMedium::RemoveFront(fog, fog), ViewAtmosphere::Identity()));

	// Red gone in front, green and blue not: each channel stands for itself
	const ViewAtmosphere::Medium front = MakeMedium(float3(0.0f, 0.5f, 1.0f), float3(1.0f, 0.5f, 0.0f));
	const ViewAtmosphere::Medium back = MakeMedium(0.25f, 0.75f);
	const ViewAtmosphere::Medium expected = MakeMedium(float3(1.0f, 0.25f, 0.25f), float3(0.0f, 0.75f, 0.75f));
	ASSERT(IsTrue, IsSame(ViewMedium::RemoveFront(Join(front, back), front), expected));
}

	/// @tags medium, atmosphere, robustness
	[numthreads(1, 1, 1)] void TestRemoveFrontNeverTakesLightAway()
{
	// Two texture reads of one stretch can differ by a little, so that the whole holds less than its front
	const ViewAtmosphere::Medium front = MakeMedium(0.5f, 0.3f);
	const ViewAtmosphere::Medium left = ViewMedium::RemoveFront(MakeMedium(0.501f, 0.299f), front);
	ASSERT(IsTrue, all(left.transmittance == 1.0f) && all(left.luminance == 0.0f));
}

/** @brief A cloud as seen in front of a point at distance. */
ViewAtmosphere::Medium FadeCloud(ViewAtmosphere::Medium cloud, float cloudDistance, float distance)
{
	const float visibility = ViewMedium::GetCloudVisibility(distance, cloudDistance);
	return MakeMedium(lerp(1.0f, cloud.transmittance, visibility), cloud.luminance * visibility);
}

/// @tags medium, clouds
[numthreads(1, 1, 1)] void TestCloudIsCountedOnce() {
	const float meter = 1.0f / GAME_UNIT_TO_M;
	const float cloudDistance = 100.0f * meter;
	const ViewAtmosphere::Medium cloud = MakeMedium(0.2f, 1.0f);
	// The surface before, inside and past the cloud's fade, and the mirrored point inside and past it
	const float2 distances[5] = { float2(50, 300), float2(120, 120), float2(120, 128), float2(120, 300), float2(200, 300) };
	for (uint i = 0; i < 5; ++i) {
		const float surface = distances[i].x * meter;
		const float mirrored = distances[i].y * meter;
		const ViewAtmosphere::Medium whole = FadeCloud(cloud, cloudDistance, mirrored);
		const ViewAtmosphere::Medium behind = ViewMedium::RemoveFrontCloud(whole, cloudDistance, mirrored, surface);
		ASSERT(IsTrue, IsSame(Join(FadeCloud(cloud, cloudDistance, surface), behind), whole));
	}
}
