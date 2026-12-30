// Tests for the lookup that ties GPU pass and resource names to features (src/Utils/FeatureNames.h).

#include "Utils/FeatureNames.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("A name prefix resolves to the feature that owns it", "[featurenames]")
{
	STATIC_REQUIRE(Util::ParseFeatureName("SSPP::Simulate").feature == "ScreenSpacePhysicalParticles");
	STATIC_REQUIRE(Util::ParseFeatureName("SnowDeformation::Height").feature == "SnowDeformation");
	STATIC_REQUIRE(Util::ParseFeatureName("SCM::Pass::Eye").feature == "LightLimitFix");
	STATIC_REQUIRE(Util::ParseFeatureName("SCM::Pass::Eye").label == "Pass::Eye");
	STATIC_REQUIRE(Util::OwningFeature("IBL") == "ImageBasedLighting");
}

TEST_CASE("A name without a separator has no feature", "[featurenames]")
{
	STATIC_REQUIRE(Util::ParseFeatureName("SSPP").feature.empty());
	STATIC_REQUIRE(Util::ParseFeatureName("Plain name").label == "Plain name");
	STATIC_REQUIRE(Util::ParseFeatureName("").feature.empty());
}

TEST_CASE("The feature filter matches every prefix of a feature", "[featurenames]")
{
	STATIC_REQUIRE(Util::IsFeatureName("SCM::Atlas", "LightLimitFix"));
	STATIC_REQUIRE(Util::IsFeatureName("LightLimitFix::Cull", "LightLimitFix"));
	STATIC_REQUIRE_FALSE(Util::IsFeatureName("LightLimitFixer::Cull", "LightLimitFix"));
	STATIC_REQUIRE(Util::IsFeatureName("Anything", ""));
}
