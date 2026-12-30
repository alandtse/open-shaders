#include "Features/Upscaling/RuntimeUpscalerPolicy.h"

#include <catch2/catch_test_macros.hpp>
#include <limits>

using RuntimeUpscalerPolicy::ManualExposure;
using RuntimeUpscalerPolicy::ReleaseProbeDevice;
using RuntimeUpscalerPolicy::UseAutoExposure;
using RuntimeUpscalerPolicy::UseRuntimeProvider;

TEST_CASE("Only an active DX12 session can opt out of automatic FSR exposure", "[RuntimeUpscalerPolicy]")
{
	STATIC_CHECK(UseAutoExposure(false, false));
	STATIC_CHECK(UseAutoExposure(false, true));
	STATIC_CHECK(UseAutoExposure(true, true));
	STATIC_CHECK_FALSE(UseAutoExposure(true, false));
}

TEST_CASE("Manual FSR exposure is bounded and defaults to neutral", "[RuntimeUpscalerPolicy]")
{
	CHECK(ManualExposure(0.f) == 0.125f);
	CHECK(ManualExposure(1.f) == 1.f);
	CHECK(ManualExposure(2.5f) == 2.5f);
	CHECK(ManualExposure(20.f) == 8.f);
	CHECK(ManualExposure(std::numeric_limits<float>::quiet_NaN()) == 1.f);
	CHECK(ManualExposure(std::numeric_limits<float>::infinity()) == 1.f);
}

TEST_CASE("AMD uses the runtime provider with or without an upgrade", "[RuntimeUpscalerPolicy]")
{
	STATIC_CHECK(UseRuntimeProvider(true, true, false));
	STATIC_CHECK(UseRuntimeProvider(true, true, true));
}

TEST_CASE("Other vendors use the runtime provider only for a selected upgrade", "[RuntimeUpscalerPolicy]")
{
	STATIC_CHECK_FALSE(UseRuntimeProvider(true, false, false));
	STATIC_CHECK(UseRuntimeProvider(true, false, true));
}

TEST_CASE("A missing provider is never used", "[RuntimeUpscalerPolicy]")
{
	STATIC_CHECK_FALSE(UseRuntimeProvider(false, true, true));
	STATIC_CHECK_FALSE(UseRuntimeProvider(false, false, true));
}

TEST_CASE("The probe releases only an unused device it created", "[RuntimeUpscalerPolicy]")
{
	STATIC_CHECK(ReleaseProbeDevice(true, false, false));
	STATIC_CHECK_FALSE(ReleaseProbeDevice(false, false, false));
	STATIC_CHECK_FALSE(ReleaseProbeDevice(true, true, false));
	STATIC_CHECK_FALSE(ReleaseProbeDevice(true, false, true));
}
