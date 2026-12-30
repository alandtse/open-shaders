#include "Features/RealRain/RainModel.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace
{
	constexpr float kSwingTolerance = 1e-6f;
	constexpr float kDirectionTolerance = 1e-5f;
	constexpr float kDensityTolerance = 1e-4f;
	constexpr float kSizeTolerance = 1e-6f;
	constexpr float kCameraVelocityTolerance = 1e-3f;
	constexpr float kCameraStepTolerance = 1e-4f;
	constexpr float kHistoryTolerance = 1e-3f;
	constexpr float kLightTolerance = 1e-5f;

	RainModel::LightList::Candidate MakeLight(std::uintptr_t a_id, float a_rank, float a_x, float a_y, std::uint32_t a_flags)
	{
		return {
			.key = reinterpret_cast<const void*>(a_id),
			.rank = a_rank,
			.position = { a_x, a_y, 0.0f, 0.0f },
			.color = { 1.0f, 1.0f, 1.0f, 1.0f },
			.flags = a_flags,
		};
	}
}

TEST_CASE("StormSwing stays within [-1, 1] over a long time range", "[rain]")
{
	float minimum = 0.0f;
	float maximum = 0.0f;
	bool finite = true;
	for (int i = -50000; i <= 50000; ++i) {
		const float swing = RainModel::StormSwing(static_cast<float>(i) * 0.4f);
		finite = finite && std::isfinite(swing);
		minimum = std::min(minimum, swing);
		maximum = std::max(maximum, swing);
	}
	CHECK(finite);
	CHECK(minimum >= -1.0f - kSwingTolerance);
	CHECK(maximum <= 1.0f + kSwingTolerance);
	CHECK(minimum < -0.5f);
	CHECK(maximum > 0.5f);
}

TEST_CASE("MakeWind returns unit directions swinging by veer times StormSwing", "[rain]")
{
	const float angle = 0.7f;
	const float speed = 6.5f;
	const float gustiness = 0.8f;
	const float gustTime = 13.4f;

	const auto calm = RainModel::MakeWind(angle, speed, 0.0f, gustTime);
	CHECK(calm.veer == 0.0f);
	CHECK(calm.direction.x == Catch::Approx(calm.mean.x).margin(kDirectionTolerance));
	CHECK(calm.direction.y == Catch::Approx(calm.mean.y).margin(kDirectionTolerance));
	CHECK(std::hypot(calm.direction.x, calm.direction.y) == Catch::Approx(1.0f).margin(kDirectionTolerance));
	CHECK(std::hypot(calm.mean.x, calm.mean.y) == Catch::Approx(1.0f).margin(kDirectionTolerance));

	const auto gusty = RainModel::MakeWind(angle, speed, gustiness, gustTime);
	CHECK(std::hypot(gusty.direction.x, gusty.direction.y) == Catch::Approx(1.0f).margin(kDirectionTolerance));
	CHECK(std::hypot(gusty.mean.x, gusty.mean.y) == Catch::Approx(1.0f).margin(kDirectionTolerance));
	CHECK(gusty.veer > 0.0f);
	const float turn = gusty.veer * RainModel::StormSwing(gustTime);
	CHECK(gusty.direction.x == Catch::Approx(gusty.mean.x * std::cos(turn) - gusty.mean.y * std::sin(turn)).margin(kDirectionTolerance));
	CHECK(gusty.direction.y == Catch::Approx(gusty.mean.x * std::sin(turn) + gusty.mean.y * std::cos(turn)).margin(kDirectionTolerance));
}

TEST_CASE("AdvanceFall wraps over speed-step volumes and ignores zero time or volume", "[rain]")
{
	const float volumeSize = 10.0f;
	const double period = static_cast<double>(RainModel::kFallSpeedSteps) * volumeSize;

	CHECK(RainModel::AdvanceFall(0.5 * period, 0.0f, volumeSize) == Catch::Approx(0.5 * period));
	CHECK(RainModel::AdvanceFall(period, 0.0f, volumeSize) == Catch::Approx(0.0).margin(1e-9));
	CHECK(RainModel::AdvanceFall(2.5 * period, 0.0f, volumeSize) == Catch::Approx(0.5 * period));
	CHECK(RainModel::AdvanceFall(1.25, 0.5f, 0.0f) == 1.25);
	CHECK(RainModel::AdvanceFall(0.0, 0.0f, volumeSize) == 0.0);

	const float frameSeconds = 1.0f / 60.0f;
	CHECK(RainModel::ReferenceFallSpeed() > 0.0f);
	CHECK(RainModel::AdvanceFall(0.0, frameSeconds, volumeSize) == Catch::Approx(-RainModel::ReferenceFallSpeed() * frameSeconds));

	double fall = 0.0;
	for (int i = 0; i < 2000; ++i) {
		fall = RainModel::AdvanceFall(fall, frameSeconds, volumeSize);
		REQUIRE(std::isfinite(fall));
		REQUIRE(std::abs(fall) < period);
	}
}

TEST_CASE("VolumeCopies matches density at the reference rain rate and grows with rain rate", "[rain]")
{
	const float density = 8.0f;
	CHECK(RainModel::VolumeCopies(density, RainModel::kReferenceRainRate) == Catch::Approx(density).margin(kDensityTolerance));
	const float drizzle = RainModel::VolumeCopies(density, 1.0f);
	const float heavy = RainModel::VolumeCopies(density, RainModel::kReferenceRainRate);
	const float downpour = RainModel::VolumeCopies(density, 50.0f);
	CHECK(drizzle < heavy);
	CHECK(heavy < downpour);
}

TEST_CASE("Rain size classes stay finite and positive and sum to their cross-section", "[rain]")
{
	for (const float rainRate : { 0.0f, 1e-12f, 0.1f, 1.0f, RainModel::kReferenceRainRate, 50.0f }) {
		for (const float storminess : { 0.0f, 0.5f, 1.0f }) {
			CAPTURE(rainRate, storminess);
			const auto sizes = RainModel::GetSizeClasses(rainRate, storminess);
			CHECK(std::isfinite(sizes.slope));
			CHECK(sizes.slope > 0.0f);
			float totalCrossSection = 0.0f;
			for (const auto& sizeClass : sizes.classes) {
				const std::array<float, 4> values{ sizeClass.x, sizeClass.y, sizeClass.z, sizeClass.w };
				for (const float value : values) {
					CHECK(std::isfinite(value));
					CHECK(value > 0.0f);
				}
				totalCrossSection += sizeClass.y;
			}
			CHECK(std::isfinite(sizes.crossSection));
			CHECK(sizes.crossSection == Catch::Approx(totalCrossSection).margin(kSizeTolerance));
		}
	}
}

TEST_CASE("CameraMotion ignores the first sample and converges on steady motion", "[rain]")
{
	RainModel::CameraMotion motion;
	CHECK(motion.Update({ 10.0f, 20.0f }, 0.1f));
	CHECK(motion.step.x == 0.0f);
	CHECK(motion.step.y == 0.0f);
	CHECK(motion.velocity.x == 0.0f);
	CHECK(motion.velocity.y == 0.0f);

	const DirectX::XMFLOAT2 velocity{ 3.0f, -1.25f };
	const float dt = 0.1f;
	DirectX::XMFLOAT2 position{ 10.0f, 20.0f };
	for (int i = 0; i < 100; ++i) {
		position.x += velocity.x * dt;
		position.y += velocity.y * dt;
		CHECK(motion.Update(position, dt));
		CHECK(motion.step.x == Catch::Approx(velocity.x * dt).margin(kCameraStepTolerance));
		CHECK(motion.step.y == Catch::Approx(velocity.y * dt).margin(kCameraStepTolerance));
	}
	CHECK(motion.velocity.x == Catch::Approx(velocity.x).margin(kCameraVelocityTolerance));
	CHECK(motion.velocity.y == Catch::Approx(velocity.y).margin(kCameraVelocityTolerance));

	motion.Reset();
	CHECK(motion.Update({ 1000.0f, 0.0f }, dt));
	CHECK(motion.step.x == 0.0f);
	CHECK(motion.step.y == 0.0f);
}

TEST_CASE("CameraMotion treats a teleport as no motion", "[rain]")
{
	RainModel::CameraMotion motion;
	CHECK(motion.Update({ 0.0f, 0.0f }, 0.1f));
	CHECK(motion.Update({ 0.3f, 0.0f }, 0.1f));
	CHECK(motion.velocity.x > 0.0f);

	CHECK_FALSE(motion.Update({ 100.0f, 0.0f }, 0.1f));
	CHECK(motion.step.x == 0.0f);
	CHECK(motion.step.y == 0.0f);
	CHECK(motion.velocity.x == 0.0f);
	CHECK(motion.velocity.y == 0.0f);

	CHECK(motion.Update({ 100.3f, 0.0f }, 0.1f));
	CHECK(motion.step.x == Catch::Approx(0.3f).margin(kCameraStepTolerance));
}

TEST_CASE("MotionHistory records constant travel with a steady drift rate", "[rain]")
{
	RainModel::MotionHistory history;
	const DirectX::XMFLOAT2 velocity{ 1.5f, -0.75f };
	const float samplePeriod = 1.0f / RainModel::MotionHistory::kRate;
	for (std::uint32_t i = 0; i < RainModel::MotionHistory::kSize + 26; ++i)
		history.Advance({ velocity.x * samplePeriod, velocity.y * samplePeriod }, samplePeriod);
	const float partial = 0.01f;
	history.Advance({ velocity.x * partial, velocity.y * partial }, partial);
	REQUIRE(history.Count() == RainModel::MotionHistory::kSize);
	REQUIRE(history.Age() < samplePeriod);

	std::array<DirectX::XMFLOAT4, RainModel::MotionHistory::kTableSize> table{};
	history.FillDriftTable(velocity, table);
	const float tableStep = 0.5f / RainModel::MotionHistory::kRate;
	const std::uint32_t checkedEntries = 2 * RainModel::MotionHistory::kSize;
	for (std::uint32_t j = 0; j < checkedEntries; ++j) {
		CHECK(table[j].z == Catch::Approx(velocity.x).margin(kHistoryTolerance));
		CHECK(table[j].w == Catch::Approx(velocity.y).margin(kHistoryTolerance));
	}
	for (std::uint32_t j = 1; j + 1 < checkedEntries; ++j) {
		CHECK(table[j + 1].x - table[j].x == Catch::Approx(velocity.x * tableStep).margin(kHistoryTolerance));
		CHECK(table[j + 1].y - table[j].y == Catch::Approx(velocity.y * tableStep).margin(kHistoryTolerance));
	}
}

TEST_CASE("MotionHistory count saturates and age stays below one sample period", "[rain]")
{
	RainModel::MotionHistory history;
	const float dt = 0.02f;
	const float samplePeriod = 1.0f / RainModel::MotionHistory::kRate;
	float maximumAge = 0.0f;
	for (int i = 0; i < 2500; ++i) {
		history.Advance({ 0.1f, 0.0f }, dt);
		maximumAge = std::max(maximumAge, history.Age());
	}
	CHECK(maximumAge < samplePeriod);
	CHECK(history.Count() == RainModel::MotionHistory::kSize);
}

TEST_CASE("MotionHistory reset forgets the recorded history", "[rain]")
{
	RainModel::MotionHistory history;
	const float samplePeriod = 1.0f / RainModel::MotionHistory::kRate;
	for (int i = 0; i < 100; ++i)
		history.Advance({ 1.0f, 2.0f }, samplePeriod);
	REQUIRE(history.Count() > 0);

	history.Reset();
	history.Advance({ 0.0f, 0.0f }, samplePeriod);
	CHECK(history.Count() == 1);
	CHECK(history.Age() < samplePeriod);

	std::array<DirectX::XMFLOAT4, RainModel::MotionHistory::kTableSize> table{};
	history.FillDriftTable({ 0.0f, 0.0f }, table);
	float maximumEntry = 0.0f;
	for (const auto& entry : table)
		maximumEntry = std::max({ maximumEntry, std::abs(entry.x), std::abs(entry.y), std::abs(entry.z), std::abs(entry.w) });
	CHECK(maximumEntry == 0.0f);
}

TEST_CASE("LightList writes at most kMaxLights lights", "[rain]")
{
	RainModel::LightList lights;
	std::vector<RainModel::LightList::Candidate> candidates;
	for (std::uint32_t i = 0; i < RainModel::LightList::kMaxLights + 4; ++i)
		candidates.push_back(MakeLight(0x10000 + i * 0x140, 10.0f - static_cast<float>(i), static_cast<float>(i), 0.0f, i + 1));
	lights.Update(candidates, 1.0f);

	std::array<DirectX::XMFLOAT4, RainModel::LightList::kMaxLights> positions{}, colors{};
	std::array<std::uint32_t, RainModel::LightList::kMaxLights> flags{};
	const std::uint32_t written = lights.Write(positions, colors, flags);
	CHECK(written == RainModel::LightList::kMaxLights);
	std::array<bool, RainModel::LightList::kMaxLights + 4> seen{};
	for (std::uint32_t i = 0; i < written; ++i) {
		REQUIRE(flags[i] >= 1);
		REQUIRE(flags[i] <= seen.size());
		CHECK_FALSE(seen[flags[i] - 1]);
		seen[flags[i] - 1] = true;
		CHECK(positions[i].x == Catch::Approx(static_cast<float>(flags[i] - 1)).margin(kLightTolerance));
	}
	for (std::uint32_t i = 0; i < RainModel::LightList::kMaxLights; ++i)
		CHECK(seen[i]);
}

TEST_CASE("LightList fades a new light in and a removed light out at its last position", "[rain]")
{
	RainModel::LightList lights;
	std::array<DirectX::XMFLOAT4, RainModel::LightList::kMaxLights> positions{}, colors{};
	std::array<std::uint32_t, RainModel::LightList::kMaxLights> flags{};

	std::vector<RainModel::LightList::Candidate> frame{ MakeLight(0x20000, 1.0f, 5.0f, 6.0f, 0x11) };
	lights.Update(frame, 0.15f);
	REQUIRE(lights.Write(positions, colors, flags) == 1);
	CHECK(positions[0].x == 5.0f);
	CHECK(positions[0].y == 6.0f);
	CHECK(flags[0] == 0x11);
	CHECK(colors[0].w == Catch::Approx(0.5f).margin(kLightTolerance));

	frame = { MakeLight(0x20000, 1.0f, 5.0f, 6.0f, 0x11) };
	lights.Update(frame, 0.15f);
	REQUIRE(lights.Write(positions, colors, flags) == 1);
	CHECK(colors[0].w == Catch::Approx(1.0f).margin(kLightTolerance));

	frame = { MakeLight(0x20000, 1.0f, 7.0f, 8.0f, 0x11) };
	lights.Update(frame, 0.0f);
	REQUIRE(lights.Write(positions, colors, flags) == 1);
	CHECK(positions[0].x == 7.0f);
	CHECK(positions[0].y == 8.0f);

	frame.clear();
	lights.Update(frame, 0.15f);
	REQUIRE(lights.Write(positions, colors, flags) == 1);
	CHECK(positions[0].x == 7.0f);
	CHECK(positions[0].y == 8.0f);
	CHECK(colors[0].w == Catch::Approx(0.5f).margin(kLightTolerance));
	CHECK(flags[0] == 0x11);

	lights.Update(frame, 0.15f);
	CHECK(lights.Write(positions, colors, flags) == 0);
}

TEST_CASE("LightList keeps listed lights against near-equal challengers but accepts brighter ones", "[rain]")
{
	RainModel::LightList lights;
	const auto makeFrame = [](float a_challengerRank) {
		std::vector<RainModel::LightList::Candidate> frame;
		for (std::uint32_t i = 0; i < RainModel::LightList::kMaxLights; ++i) {
			frame.push_back(MakeLight(0x30000 + i * 0x140, static_cast<float>(RainModel::LightList::kMaxLights - i),
				static_cast<float>(i), 0.0f, 0x100 + i));
		}
		frame.push_back(MakeLight(0x40000, a_challengerRank, 99.0f, 0.0f, 0x999));
		return frame;
	};

	std::array<DirectX::XMFLOAT4, RainModel::LightList::kMaxLights> positions{}, colors{};
	std::array<std::uint32_t, RainModel::LightList::kMaxLights> flags{};
	auto frame = makeFrame(0.0f);
	lights.Update(frame, 1.0f);
	REQUIRE(lights.Write(positions, colors, flags) == RainModel::LightList::kMaxLights);
	for (std::uint32_t i = 0; i < RainModel::LightList::kMaxLights; ++i) {
		REQUIRE(flags[i] >= 0x100);
		REQUIRE(flags[i] < 0x100 + RainModel::LightList::kMaxLights);
		const std::uint32_t id = flags[i] - 0x100;
		CHECK(positions[i].x == Catch::Approx(static_cast<float>(id)).margin(kLightTolerance));
	}

	frame = makeFrame(1.05f);
	lights.Update(frame, 1.0f);
	REQUIRE(lights.Write(positions, colors, flags) == RainModel::LightList::kMaxLights);
	bool challengerListed = false;
	std::array<bool, RainModel::LightList::kMaxLights> seen{};
	for (std::uint32_t i = 0; i < RainModel::LightList::kMaxLights; ++i) {
		if (flags[i] == 0x999) {
			challengerListed = true;
			continue;
		}
		REQUIRE(flags[i] >= 0x100);
		REQUIRE(flags[i] < 0x100 + RainModel::LightList::kMaxLights);
		const std::uint32_t id = flags[i] - 0x100;
		CHECK_FALSE(seen[id]);
		seen[id] = true;
		CHECK(positions[i].x == Catch::Approx(static_cast<float>(id)).margin(kLightTolerance));
	}
	CHECK_FALSE(challengerListed);
	for (const bool listed : seen)
		CHECK(listed);

	frame = makeFrame(2.0f);
	lights.Update(frame, 1.0f);
	REQUIRE(lights.Write(positions, colors, flags) == RainModel::LightList::kMaxLights);
	challengerListed = false;
	seen.fill(false);
	for (std::uint32_t i = 0; i < RainModel::LightList::kMaxLights; ++i) {
		if (flags[i] == 0x999) {
			challengerListed = true;
			CHECK(positions[i].x == Catch::Approx(99.0f).margin(kLightTolerance));
			continue;
		}
		REQUIRE(flags[i] >= 0x100);
		REQUIRE(flags[i] < 0x100 + RainModel::LightList::kMaxLights);
		const std::uint32_t id = flags[i] - 0x100;
		CHECK_FALSE(seen[id]);
		seen[id] = true;
		CHECK(positions[i].x == Catch::Approx(static_cast<float>(id)).margin(kLightTolerance));
	}
	CHECK(challengerListed);
	CHECK_FALSE(seen[RainModel::LightList::kMaxLights - 1]);
	for (std::uint32_t id = 0; id + 1 < RainModel::LightList::kMaxLights; ++id)
		CHECK(seen[id]);
}

TEST_CASE("Gusts at zero gustiness keep mean rain and no push", "[rain]")
{
	RainModel::Gusts gusts;
	const RainModel::Wind wind{};
	gusts.Update(wind, { .gustiness = 0.0f,
						   .seconds = 0.25f,
						   .eye = { 120.0f, -40.0f },
						   .engineDrift = 0.0f,
						   .windSensitivity = 1.0f,
						   .volumeSize = 20.0f });
	CHECK(gusts.atCamera == 1.0f);
	CHECK(gusts.pushVelocity.x == 0.0f);
	CHECK(gusts.pushVelocity.y == 0.0f);
	CHECK(gusts.push[0] == 0.0);
	CHECK(gusts.push[1] == 0.0);
}

TEST_CASE("Gusts wrap their push within the rain volume", "[rain]")
{
	RainModel::Gusts gusts;
	const RainModel::Wind wind{ .direction = { 0.6f, 0.8f }, .speed = 12.0f, .mean = { 0.6f, 0.8f }, .veer = 0.0f };
	const float volumeSize = 7.0f;
	bool moved = false;
	for (int i = 0; i < 200; ++i) {
		gusts.Update(wind, { .gustiness = 1.0f,
							   .seconds = 0.05f,
							   .eye = { 500.0f, -300.0f },
							   .engineDrift = 0.0f,
							   .windSensitivity = 1.0f,
							   .volumeSize = volumeSize });
		CHECK(std::isfinite(gusts.push[0]));
		CHECK(std::isfinite(gusts.push[1]));
		CHECK(std::abs(gusts.push[0]) < volumeSize);
		CHECK(std::abs(gusts.push[1]) < volumeSize);
		moved = moved || gusts.push[0] != 0.0 || gusts.push[1] != 0.0;
	}
	CHECK(moved);
}

TEST_CASE("Gust sheets gather rain and push it where the engine already drifts it with the wind", "[rain]")
{
	RainModel::Gusts gusts;
	const RainModel::Wind wind{ .direction = { 0.6f, 0.8f }, .speed = 12.0f, .mean = { 0.6f, 0.8f }, .veer = 0.0f };
	float heaviest = 0.0f;
	float fastest = 0.0f;
	for (int i = 0; i < 2400; ++i) {
		gusts.Update(wind, { .gustiness = 1.0f,
							   .seconds = 0.05f,
							   .eye = { 500.0f, -300.0f },
							   .engineDrift = wind.speed,
							   .windSensitivity = 1.0f,
							   .volumeSize = 7.0f });
		heaviest = std::max(heaviest, gusts.atCamera);
		fastest = std::max(fastest, std::hypot(gusts.pushVelocity.x, gusts.pushVelocity.y));
	}
	CHECK(heaviest > 1.0f);
	CHECK(fastest > 0.0f);
}
