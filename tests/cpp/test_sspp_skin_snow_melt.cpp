#include "Features/ScreenSpacePhysicalParticles/Actors/SkinSnowMelt.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <limits>

using namespace ScreenSpacePhysicalParticles;

namespace
{
	float StoredAmount(const SkinSnowMelt& a_melt, float a_seconds)
	{
		return std::exp(-kDecayPerLifetime * a_seconds / a_melt.lifetime);
	}
}

TEST_CASE("Snow on skin thaws within the snow lifetime or the skin limit", "[sspp][snow]")
{
	CHECK(StoredAmount(MeltOnSkin(60.0F, 20.0F), kMaximumSkinSnowSeconds) == Catch::Approx(SSPP_SKIN_THAW_LEVEL));
	CHECK(StoredAmount(MeltOnSkin(0.25F, 20.0F), 0.25F) == Catch::Approx(SSPP_SKIN_THAW_LEVEL));
}

TEST_CASE("Meltwater dries to 1/256 over its own duration", "[sspp][snow]")
{
	for (const float duration : { 5.0F, 20.0F, 30.0F }) {
		const auto melt = MeltOnSkin(2.1F, duration);
		const float thawed = StoredAmount(melt, kMaximumSkinSnowSeconds + duration) / SSPP_SKIN_THAW_LEVEL;
		CHECK(std::pow(thawed, melt.meltwaterExponent) == Catch::Approx(1.0F / 256.0F));
		CHECK(std::pow(melt.driedAmount / SSPP_SKIN_THAW_LEVEL, melt.meltwaterExponent) == Catch::Approx(1.0F / 256.0F));
	}
}

TEST_CASE("Meltwater of a brief snow deposit dries before its stored amount underflows", "[sspp][snow]")
{
	for (const float snowLifetime : { 0.01F, 0.1F, 0.25F }) {
		const auto melt = MeltOnSkin(snowLifetime, 30.0F);
		CHECK(melt.driedAmount > std::numeric_limits<float>::min());
		CHECK(std::pow(melt.driedAmount / SSPP_SKIN_THAW_LEVEL, melt.meltwaterExponent) == Catch::Approx(1.0F / 256.0F).epsilon(1e-3));
	}
}

TEST_CASE("Skin keeps the plain snow fade without meltwater or melting", "[sspp][snow]")
{
	for (const float duration : { 0.0F, std::numeric_limits<float>::min() }) {
		const auto noWater = MeltOnSkin(2.1F, duration);
		CHECK(noWater.lifetime == 2.1F);
		CHECK(noWater.meltwaterExponent == 0.0F);
		CHECK(noWater.driedAmount == kFadedSnow);
	}
	CHECK(std::isfinite(MeltOnSkin(2.1F, kMinimumMeltwaterDuration).meltwaterExponent));
	const auto frozen = MeltOnSkin(0.0F, 20.0F);
	CHECK(frozen.lifetime == 0.0F);
	CHECK(frozen.meltwaterExponent == 0.0F);
}
