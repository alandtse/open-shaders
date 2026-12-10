#include "VRAPI/LegacyWindInterface.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>

using namespace CSPluginAPI;
using Decision = VRUpscalingTransitionProfileDecision;

namespace
{
	// Frozen copies of shipped consumer interfaces; never update them to match this repo.
	namespace os2260
	{
		struct ICSInterface001
		{
			virtual unsigned int getBuildNumber() = 0;
			virtual bool GetSSSEnabled() = 0;
			virtual void SetSSSEnabled(bool enabled) = 0;
			virtual bool GetSSGIEnabled() = 0;
			virtual void SetSSGIEnabled(bool enabled) = 0;
			virtual bool GetVolumetricLightingExteriorEnabled() = 0;
			virtual void SetVolumetricLightingExteriorEnabled(bool enabled) = 0;
			virtual UpscalePreset GetUpscalePreset() = 0;
			virtual void SetUpscalePreset(UpscalePreset preset) = 0;
			virtual bool GetLightLimitFixContactShadowsEnabled() = 0;
			virtual void SetLightLimitFixContactShadowsEnabled(bool enabled) = 0;
			virtual DLSSProfile GetDLSSProfile() = 0;
			virtual void SetDLSSProfile(DLSSProfile profile) = 0;
			virtual bool GetRenderAtUpscaleResEnabled() = 0;
			virtual void SetRenderAtUpscaleResEnabled(bool enabled) = 0;
			virtual bool GetRenderAtUpscaleResActive() = 0;
			virtual void SetVRUpscalingTransitionProfile(bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile) = 0;
			virtual UpscaleMethod GetUpscaleMethod() = 0;
			virtual void SetUpscaleMethod(UpscaleMethod method) = 0;
			virtual void SetVRUpscalingTransitionProfileForMethod(UpscaleMethod method, bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile) = 0;
			virtual uint32_t GetVRUpscalingApplyBlockReasons() = 0;
			virtual bool IsVRUpscalingProfileApplyAllowed() = 0;
			virtual bool SampleWind(const WindVector* positions, WindSample* samples, uint32_t count) = 0;
			virtual bool SampleWindExcludingHavokImpulses(const WindVector* positions, WindSampleWithHavokExclusion* samples, uint32_t count) = 0;
		};
	}

	namespace csx321
	{
		struct ICSInterface001
		{
			virtual unsigned int getBuildNumber() = 0;
			virtual bool GetSSSEnabled() = 0;
			virtual void SetSSSEnabled(bool enabled) = 0;
			virtual bool GetSSGIEnabled() = 0;
			virtual void SetSSGIEnabled(bool enabled) = 0;
			virtual bool GetVolumetricLightingExteriorEnabled() = 0;
			virtual void SetVolumetricLightingExteriorEnabled(bool enabled) = 0;
			virtual UpscalePreset GetUpscalePreset() = 0;
			virtual void SetUpscalePreset(UpscalePreset preset) = 0;
			virtual bool GetLightLimitFixContactShadowsEnabled() = 0;
			virtual void SetLightLimitFixContactShadowsEnabled(bool enabled) = 0;
			virtual DLSSProfile GetDLSSProfile() = 0;
			virtual void SetDLSSProfile(DLSSProfile profile) = 0;
			virtual bool GetRenderAtUpscaleResEnabled() = 0;
			virtual void SetRenderAtUpscaleResEnabled(bool enabled) = 0;
			virtual bool GetRenderAtUpscaleResActive() = 0;
			virtual void SetVRUpscalingTransitionProfile(bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile) = 0;
			virtual UpscaleMethod GetUpscaleMethod() = 0;
			virtual void SetUpscaleMethod(UpscaleMethod method) = 0;
			virtual void SetVRUpscalingTransitionProfileForMethod(UpscaleMethod method, bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile) = 0;
			virtual uint32_t GetVRUpscalingApplyBlockReasons() = 0;
			virtual bool IsVRUpscalingProfileApplyAllowed() = 0;
			virtual Decision GetVRUpscalingTransitionProfileDecision(UpscaleMethod method, bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile) = 0;
		};
	}

	enum class Call
	{
		kNone,
		kTransitionDecision,
		kExcludingWind
	};

	struct RecordingProvider final : detail::LegacyWindInterface
	{
		Call lastCall = Call::kNone;
		UpscaleMethod method{};
		bool renderScaleModeEnabled{};
		UpscalePreset preset{};
		DLSSProfile profile{};
		const WindVector* positions{};
		uint32_t count{};

		unsigned int getBuildNumber() override { return 0; }
		bool GetSSSEnabled() override { return false; }
		void SetSSSEnabled(bool) override {}
		bool GetSSGIEnabled() override { return false; }
		void SetSSGIEnabled(bool) override {}
		bool GetVolumetricLightingExteriorEnabled() override { return false; }
		void SetVolumetricLightingExteriorEnabled(bool) override {}
		UpscalePreset GetUpscalePreset() override { return {}; }
		void SetUpscalePreset(UpscalePreset) override {}
		bool GetLightLimitFixContactShadowsEnabled() override { return false; }
		void SetLightLimitFixContactShadowsEnabled(bool) override {}
		DLSSProfile GetDLSSProfile() override { return {}; }
		void SetDLSSProfile(DLSSProfile) override {}
		bool GetRenderAtUpscaleResEnabled() override { return false; }
		void SetRenderAtUpscaleResEnabled(bool) override {}
		bool GetRenderAtUpscaleResActive() override { return false; }
		void SetVRUpscalingTransitionProfile(bool, UpscalePreset, DLSSProfile) override {}
		UpscaleMethod GetUpscaleMethod() override { return {}; }
		void SetUpscaleMethod(UpscaleMethod) override {}
		void SetVRUpscalingTransitionProfileForMethod(UpscaleMethod, bool, UpscalePreset, DLSSProfile) override {}
		uint32_t GetVRUpscalingApplyBlockReasons() override { return 0; }
		bool IsVRUpscalingProfileApplyAllowed() override { return false; }

		Decision GetVRUpscalingTransitionProfileDecision(UpscaleMethod a_method, bool a_renderScaleModeEnabled, UpscalePreset a_preset, DLSSProfile a_profile) override
		{
			lastCall = Call::kTransitionDecision;
			method = a_method;
			renderScaleModeEnabled = a_renderScaleModeEnabled;
			preset = a_preset;
			profile = a_profile;
			return a_method == UpscaleMethod::kDLSS ? Decision::kApply : Decision::kBlocked;
		}

		bool SampleWindExcludingHavokImpulses(const WindVector* a_positions, WindSampleWithHavokExclusion* a_samples, uint32_t a_count) override
		{
			lastCall = Call::kExcludingWind;
			positions = a_positions;
			count = a_count;
			a_samples[0].windExcludingHavokImpulses = { 4.0f, 5.0f, 6.0f };
			return true;
		}
	};

	template <class Interface>
	concept HasSampleWind = requires(Interface& a_api) { a_api.SampleWind(nullptr, nullptr, 0u); };

	template <class Interface>
	concept HasExcludingWind = requires(Interface& a_api) { a_api.SampleWindExcludingHavokImpulses(nullptr, nullptr, 0u); };

	template <class Consumer>
	Consumer* ConsumerView(RecordingProvider& a_provider)
	{
		return reinterpret_cast<Consumer*>(static_cast<ICSInterface001*>(&a_provider));
	}
}

TEST_CASE("Shared CSAP header ends at the revision-4 slots and carries no wind", "[vrapi][abi]")
{
	STATIC_REQUIRE(CSInterfaceRevision == CSInterfaceRevision004);
	STATIC_REQUIRE_FALSE(HasSampleWind<ICSInterface001>);
	STATIC_REQUIRE_FALSE(HasExcludingWind<ICSInterface001>);
	STATIC_REQUIRE(HasExcludingWind<detail::LegacyWindInterface>);
	STATIC_REQUIRE_FALSE(HasSampleWind<detail::LegacyWindInterface>);
	STATIC_REQUIRE(sizeof(detail::LegacyWindInterface) == sizeof(void*));
	STATIC_REQUIRE(offsetof(WindSample, frameId) == 56);
	STATIC_REQUIRE(offsetof(WindSampleWithHavokExclusion, windExcludingHavokImpulses) == 64);
}

TEST_CASE("Shipped CSAP enum values are fixed", "[vrapi][abi]")
{
	STATIC_REQUIRE(static_cast<uint32_t>(UpscaleMethod::kNone) == 0);
	STATIC_REQUIRE(static_cast<uint32_t>(UpscaleMethod::kTAA) == 1);
	STATIC_REQUIRE(static_cast<uint32_t>(UpscaleMethod::kFSR) == 2);
	STATIC_REQUIRE(static_cast<uint32_t>(UpscaleMethod::kDLSS) == 3);
	STATIC_REQUIRE(static_cast<uint32_t>(UpscalePreset::kNativeAA) == 0);
	STATIC_REQUIRE(static_cast<uint32_t>(UpscalePreset::kQuality) == 1);
	STATIC_REQUIRE(static_cast<uint32_t>(UpscalePreset::kBalanced) == 2);
	STATIC_REQUIRE(static_cast<uint32_t>(UpscalePreset::kPerformance) == 3);
	STATIC_REQUIRE(static_cast<uint32_t>(UpscalePreset::kUltraPerformance) == 4);
	STATIC_REQUIRE(static_cast<uint32_t>(DLSSProfile::kJ) == 0);
	STATIC_REQUIRE(static_cast<uint32_t>(DLSSProfile::kK) == 1);
	STATIC_REQUIRE(static_cast<uint32_t>(DLSSProfile::kL) == 2);
	STATIC_REQUIRE(static_cast<uint32_t>(DLSSProfile::kM) == 3);
	STATIC_REQUIRE(static_cast<uint32_t>(Decision::kBlocked) == 0);
	STATIC_REQUIRE(static_cast<uint32_t>(Decision::kNoChange) == 1);
	STATIC_REQUIRE(static_cast<uint32_t>(Decision::kApply) == 2);
}

TEST_CASE("CSX consumers reach the transition decision at slot 22", "[vrapi][abi]")
{
	RecordingProvider provider;
	auto* csx = ConsumerView<csx321::ICSInterface001>(provider);

	REQUIRE(csx->GetVRUpscalingTransitionProfileDecision(UpscaleMethod::kDLSS, true, UpscalePreset::kBalanced, DLSSProfile::kL) == Decision::kApply);
	REQUIRE(provider.lastCall == Call::kTransitionDecision);
	REQUIRE(provider.method == UpscaleMethod::kDLSS);
	REQUIRE(provider.renderScaleModeEnabled);
	REQUIRE(provider.preset == UpscalePreset::kBalanced);
	REQUIRE(provider.profile == DLSSProfile::kL);
}

TEST_CASE("Open Shaders 2.26.0 consumers keep excluded wind at slot 23", "[vrapi][abi]")
{
	RecordingProvider provider;
	auto* legacy = ConsumerView<os2260::ICSInterface001>(provider);
	const WindVector positions[2]{ { 1.0f, 2.0f, 3.0f }, {} };
	WindSampleWithHavokExclusion samples[2]{};

	REQUIRE(legacy->SampleWindExcludingHavokImpulses(positions, samples, 2));
	REQUIRE(provider.lastCall == Call::kExcludingWind);
	REQUIRE(provider.positions == positions);
	REQUIRE(provider.count == 2);
	REQUIRE(samples[0].windExcludingHavokImpulses.x == 4.0f);
	REQUIRE(samples[0].windExcludingHavokImpulses.z == 6.0f);
}
