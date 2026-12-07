#include "VRAPI/UpscalingTransition.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <type_traits>

using namespace CSPluginAPI;
using CSPluginAPI::detail::DecideUpscalingTransition;
using CSPluginAPI::detail::UpscalingTransitionSnapshot;
using CSPluginAPI::detail::UpscalingTransitionState;
using Decision = VRUpscalingTransitionProfileDecision;

namespace
{
	UpscalingTransitionState ReadyState(bool renderScaleActive = false)
	{
		UpscalingTransitionState state;
		state.ready = true;
		state.dlssAvailable = true;
		state.explicitDLSSProfile = true;
		state.renderScaleRequested = renderScaleActive;
		state.renderScaleActive = renderScaleActive;
		state.requestedMethod = UpscaleMethod::kDLSS;
		state.activeMethod = UpscaleMethod::kDLSS;
		state.requestedPreset = UpscalePreset::kQuality;
		state.activePreset = UpscalePreset::kQuality;
		state.profile = DLSSProfile::kJ;
		state.supportedDLSSProfiles.fill(true);
		return state;
	}
}

TEST_CASE("VR API transition result and virtual signatures retain their ABI", "[vrapi][abi]")
{
	STATIC_REQUIRE(std::is_same_v<std::underlying_type_t<Decision>, uint32_t>);
	STATIC_REQUIRE(static_cast<uint32_t>(Decision::kBlocked) == 0);
	STATIC_REQUIRE(static_cast<uint32_t>(Decision::kNoChange) == 1);
	STATIC_REQUIRE(static_cast<uint32_t>(Decision::kApply) == 2);
	STATIC_REQUIRE(CSInterfaceRevision004 == 4);
	STATIC_REQUIRE(CSInterfaceRevision005 == 5);
	STATIC_REQUIRE(CSInterfaceRevision == CSInterfaceRevision005);

	using TransitionMethod = Decision (ICSInterface001::*)(UpscaleMethod, bool, UpscalePreset, DLSSProfile);
	using WindMethod = bool (ICSInterface001::*)(const WindVector*, WindSample*, uint32_t);
	using WindExclusionMethod = bool (ICSInterface001::*)(const WindVector*, WindSampleWithHavokExclusion*, uint32_t);
	STATIC_REQUIRE(std::is_same_v<decltype(&ICSInterface001::GetVRUpscalingTransitionProfileDecision), TransitionMethod>);
	STATIC_REQUIRE(std::is_same_v<decltype(&ICSInterface001::SampleWind), WindMethod>);
	STATIC_REQUIRE(std::is_same_v<decltype(&ICSInterface001::SampleWindExcludingHavokImpulses), WindExclusionMethod>);
	STATIC_REQUIRE_FALSE(std::has_virtual_destructor_v<ICSInterface001>);
	STATIC_REQUIRE(sizeof(ICSInterface001) == sizeof(void*));
	STATIC_REQUIRE(offsetof(WindSample, frameId) == 56);
	STATIC_REQUIRE(offsetof(WindSampleWithHavokExclusion, windExcludingHavokImpulses) == 64);
}

TEST_CASE("VR transition preflight blocks unavailable runtime state", "[vrapi]")
{
	auto state = ReadyState();
	state.ready = false;
	CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	CHECK(DecideUpscalingTransition(state, UpscaleMethod::kFSR, false, UpscalePreset::kPerformance, DLSSProfile::kK) == Decision::kBlocked);
}

TEST_CASE("VR transition preflight rejects invalid and unsupported arguments", "[vrapi]")
{
	const auto state = ReadyState();
	CHECK(DecideUpscalingTransition(state, static_cast<UpscaleMethod>(4), false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	CHECK(DecideUpscalingTransition(state, static_cast<UpscaleMethod>(UINT32_MAX), false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	for (const auto preset : { UpscalePreset::kHoshipa, UpscalePreset::kUltraQuality, static_cast<UpscalePreset>(UINT32_MAX) }) {
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, false, preset, DLSSProfile::kJ) == Decision::kBlocked);
	}
	for (const auto profile : { DLSSProfile::kF, static_cast<DLSSProfile>(UINT32_MAX) }) {
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, profile) == Decision::kBlocked);
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kFSR, false, UpscalePreset::kQuality, profile) == Decision::kBlocked);
	}
}

TEST_CASE("VR transition preflight requires actual DLSS availability", "[vrapi]")
{
	auto state = ReadyState();
	state.dlssAvailable = false;
	state.requestedMethod = UpscaleMethod::kFSR;
	state.activeMethod = UpscaleMethod::kFSR;
	CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	CHECK(DecideUpscalingTransition(state, UpscaleMethod::kFSR, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kNoChange);
	CHECK(DecideUpscalingTransition(state, UpscaleMethod::kFSR, false, UpscalePreset::kPerformance, DLSSProfile::kJ) == Decision::kApply);
}

TEST_CASE("VR transition preflight recognizes matching requested and effective state", "[vrapi]")
{
	for (const bool active : { false, true }) {
		const auto state = ReadyState(active);
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, active, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kNoChange);
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, active, UpscalePreset::kQuality, DLSSProfile::kK) == Decision::kApply);
	}
}

TEST_CASE("VR transition preflight never advertises a live render-scale relatch", "[vrapi]")
{
	for (const bool active : { false, true }) {
		auto state = ReadyState(active);
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, !active, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
		state.renderScaleRequested = !active;
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, !active, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, active, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kApply);
	}
}

TEST_CASE("Automatic DLSS selection does not prove an explicit profile matches", "[vrapi]")
{
	for (const bool active : { false, true }) {
		auto state = ReadyState(active);
		state.explicitDLSSProfile = false;
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, active, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kApply);
		state.requestedMethod = UpscaleMethod::kFSR;
		state.activeMethod = UpscaleMethod::kFSR;
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kFSR, active, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kNoChange);
	}
}

TEST_CASE("VR preflight rejects DLSS profiles that foveation would replace", "[vrapi]")
{
	for (const bool active : { false, true }) {
		auto state = ReadyState(active);
		state.profile = DLSSProfile::kL;
		state.supportedDLSSProfiles = { false, false, true, true };
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, active, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, active, UpscalePreset::kQuality, DLSSProfile::kK) == Decision::kBlocked);
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, active, UpscalePreset::kQuality, DLSSProfile::kL) == Decision::kNoChange);
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, active, UpscalePreset::kQuality, DLSSProfile::kM) == Decision::kApply);
	}
}

TEST_CASE("FSR-to-DLSS preflight applies the destination profile restrictions", "[vrapi]")
{
	auto state = ReadyState();
	state.requestedMethod = UpscaleMethod::kFSR;
	state.activeMethod = UpscaleMethod::kFSR;
	state.supportedDLSSProfiles = { false, false, true, true };
	for (const auto profile : { DLSSProfile::kJ, DLSSProfile::kK }) {
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, profile) == Decision::kBlocked);
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kFSR, false, UpscalePreset::kQuality, profile) == Decision::kNoChange);
	}
	for (const auto profile : { DLSSProfile::kL, DLSSProfile::kM }) {
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, profile) == Decision::kApply);
	}
}

TEST_CASE("Active VR render-scale mode keeps its physical method and preset", "[vrapi]")
{
	auto state = ReadyState(true);
	CHECK(DecideUpscalingTransition(state, UpscaleMethod::kFSR, true, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, true, UpscalePreset::kPerformance, DLSSProfile::kJ) == Decision::kBlocked);
	state.requestedMethod = UpscaleMethod::kFSR;
	state.requestedPreset = UpscalePreset::kPerformance;
	CHECK(DecideUpscalingTransition(state, UpscaleMethod::kFSR, true, UpscalePreset::kPerformance, DLSSProfile::kJ) == Decision::kBlocked);
	CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, true, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kApply);
}

TEST_CASE("Inactive VR render-scale mode permits supported live method and preset changes", "[vrapi]")
{
	const auto state = ReadyState();
	for (const auto method : { UpscaleMethod::kNone, UpscaleMethod::kTAA, UpscaleMethod::kFSR, UpscaleMethod::kDLSS }) {
		for (const auto preset : { UpscalePreset::kNativeAA, UpscalePreset::kQuality, UpscalePreset::kBalanced, UpscalePreset::kPerformance, UpscalePreset::kUltraPerformance }) {
			const auto decision = DecideUpscalingTransition(state, method, false, preset, DLSSProfile::kK);
			CHECK(decision == Decision::kApply);
		}
	}
}

TEST_CASE("No-change requires both the selected and effective profile to match", "[vrapi]")
{
	auto state = ReadyState();
	SECTION("The selected method differs")
	{
		state.requestedMethod = UpscaleMethod::kFSR;
	}
	SECTION("The effective method differs")
	{
		state.activeMethod = UpscaleMethod::kFSR;
	}
	SECTION("The selected preset differs")
	{
		state.requestedPreset = UpscalePreset::kBalanced;
	}
	SECTION("The effective preset differs")
	{
		state.activePreset = UpscalePreset::kBalanced;
	}
	CHECK(DecideUpscalingTransition(state, UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kApply);
}

TEST_CASE("FSR preflight ignores supported DLSS profiles but preserves validation", "[vrapi]")
{
	for (const bool active : { false, true }) {
		auto state = ReadyState(active);
		state.requestedMethod = UpscaleMethod::kFSR;
		state.activeMethod = UpscaleMethod::kFSR;
		for (const auto profile : { DLSSProfile::kJ, DLSSProfile::kK, DLSSProfile::kL, DLSSProfile::kM }) {
			CHECK(DecideUpscalingTransition(state, UpscaleMethod::kFSR, active, UpscalePreset::kQuality, profile) == Decision::kNoChange);
		}
		CHECK(DecideUpscalingTransition(state, UpscaleMethod::kFSR, active, UpscalePreset::kQuality, DLSSProfile::kF) == Decision::kBlocked);
	}
}

TEST_CASE("VR preflight waits for consecutive stable rendered states", "[vrapi]")
{
	UpscalingTransitionSnapshot snapshot;
	auto state = ReadyState(true);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, true, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	snapshot.Publish(state);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, true, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	snapshot.Publish(state);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, true, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kNoChange);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, true, UpscalePreset::kQuality, DLSSProfile::kK) == Decision::kApply);

	state.profile = DLSSProfile::kK;
	snapshot.Publish(state);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, true, UpscalePreset::kQuality, DLSSProfile::kK) == Decision::kBlocked);
	snapshot.Publish(state);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, true, UpscalePreset::kQuality, DLSSProfile::kK) == Decision::kNoChange);
}

TEST_CASE("VR preflight invalidation covers queued and drained settings writes", "[vrapi]")
{
	UpscalingTransitionSnapshot snapshot;
	auto state = ReadyState();
	snapshot.Publish(state);
	snapshot.Publish(state);
	REQUIRE(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kNoChange);

	snapshot.Invalidate();
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	snapshot.Publish(state);
	snapshot.Invalidate();
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);

	state.requestedPreset = UpscalePreset::kBalanced;
	state.activePreset = UpscalePreset::kBalanced;
	snapshot.Publish(state);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kBalanced, DLSSProfile::kJ) == Decision::kBlocked);
	snapshot.Publish(state);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kBalanced, DLSSProfile::kJ) == Decision::kNoChange);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kApply);
}

TEST_CASE("A changed DLSS compatibility mask interrupts stable preflight", "[vrapi]")
{
	UpscalingTransitionSnapshot snapshot;
	auto state = ReadyState();
	snapshot.Publish(state);
	snapshot.Publish(state);
	REQUIRE(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kNoChange);

	state.supportedDLSSProfiles = { false, false, true, true };
	snapshot.Publish(state);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kL) == Decision::kBlocked);
	snapshot.Publish(state);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kL) == Decision::kApply);
}

TEST_CASE("Unavailable VR frames interrupt preflight readiness", "[vrapi]")
{
	UpscalingTransitionSnapshot snapshot;
	const auto ready = ReadyState();
	snapshot.Publish(ready);
	snapshot.Publish(ready);
	REQUIRE(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kNoChange);

	auto unavailable = ready;
	unavailable.ready = false;
	snapshot.Publish(unavailable);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	snapshot.Publish(unavailable);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	snapshot.Publish(ready);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kBlocked);
	snapshot.Publish(ready);
	CHECK(snapshot.Decide(UpscaleMethod::kDLSS, false, UpscalePreset::kQuality, DLSSProfile::kJ) == Decision::kNoChange);
}
