#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <random>
#include <span>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Schedules short-lived travelling gusts of four kinds around a moving observer. */
	class AmbientGusts
	{
	public:
		static constexpr unsigned kCapacity = 4;
		/** @brief Minimum horizontal wind speed that can start a gust. */
		static constexpr float kMinimumWindSpeed = 1.0e-3F;
		/** @brief Minimum wind component along an axis before it scales gust travel. */
		static constexpr float kMinimumWindComponent = 1.0e-5F;
		enum class Kind : unsigned
		{
			Along,
			Cross,
			Opposing,
			Updraft,
			Count
		};
		struct Settings
		{
			float frequency{ 4.0F };  // Average starts per minute, jittered by 20%.
			float duration{ 6.0F };   // Seconds, jittered by 20%.
			float radius{ 1050.0F };  // 15 meters at 70 game units/meter.
			float strength{ 1.0F };   // Requested peak delta-v / ambient speed, before transport and projection.
		};
		struct Sample
		{
			std::array<float, 3> position{}, acceleration{};
			float radius{};
			Kind kind{};
		};

		/** @brief Cancels every live gust and restarts the schedule. */
		void Reset() noexcept
		{
			gusts = {};
			countdown = 0.0F;
			count = 0;
			remainingKinds = 0;
		}

		/** @brief Advances the schedule and returns this step's active gusts; empty while calm, disabled or stepped with an unusable dt. */
		std::span<const Sample> Update(float dt, const std::array<float, 3>& center,
			const std::array<float, 3>& halfExtent, const std::array<float, 3>& wind,
			const Settings& settings, float halfLife = 0.0F)
		{
			count = 0;
			std::array<Kind, unsigned(Kind::Count)> available{};
			constexpr unsigned kindCount = unsigned(Kind::Count);
			for (unsigned kind = 0; kind < kindCount; ++kind)
				available[kind] = Kind(kind);
			const float speed = std::hypot(wind[0], wind[1]);
			if (settings.frequency <= 0.0F || settings.strength <= 0.0F ||
				!std::isfinite(speed) || speed < kMinimumWindSpeed) {
				Reset();
				return {};
			}
			if (!(dt > 0.0F) || !std::isfinite(dt))
				return {};
			countdown -= dt;
			if (countdown <= 0.0F) {
				const auto slot = std::find_if(gusts.begin(), gusts.end(), [](const Gust& g) { return g.age >= g.duration; });
				if (slot != gusts.end()) {
					auto& g = *slot;
					g = {};
					g.duration = std::clamp(settings.duration, 1.0F, 15.0F) * Jitter();
					g.radius = std::clamp(settings.radius, 350.0F, 7000.0F) * Jitter();
					g.strength = std::clamp(settings.strength, 0.0F, 3.0F) * Jitter();
					constexpr unsigned allKinds = (1U << kindCount) - 1;
					if (remainingKinds == 0)
						remainingKinds = allKinds;
					unsigned remaining = 0;
					for (unsigned i = 0; i < kindCount; ++i)
						if (remainingKinds & (1U << unsigned(available[i])))
							available[remaining++] = available[i];
					g.kind = available[std::min(unsigned(Random() * remaining), remaining - 1)];
					remainingKinds &= ~(1U << unsigned(g.kind));
					g.force = { wind[0], wind[1], 0.0F };
					if (g.kind == Kind::Cross) {
						const float side = Random() < 0.5F ? -1.0F : 1.0F;
						g.force = { -wind[1] * side, wind[0] * side, 0.0F };
					} else if (g.kind == Kind::Opposing) {
						g.force = { -wind[0], -wind[1], 0.0F };
					} else if (g.kind == Kind::Updraft) {
						g.force = { 0.0F, 0.0F, speed };
					}
					const float angle = Random() * 2.0F * std::numbers::pi_v<float>;
					const float distance = std::sqrt(Random()) * 0.5F * g.radius;
					const std::array offset{
						std::clamp(std::cos(angle) * distance, -halfExtent[0], halfExtent[0]),
						std::clamp(std::sin(angle) * distance, -halfExtent[1], halfExtent[1]),
						Random() * std::min(0.2F * g.radius, halfExtent[2])
					};
					float travelScale = std::min(1.0F, 2.0F * g.radius / (speed * g.duration));
					for (unsigned axis = 0; axis < 3; ++axis) {
						g.start[axis] = center[axis] + offset[axis];
						if (axis < 2 && std::abs(wind[axis]) > kMinimumWindComponent)
							travelScale = std::min(travelScale, 2.0F * (halfExtent[axis] - std::abs(offset[axis])) / (std::abs(wind[axis]) * g.duration));
					}
					g.velocity = { wind[0] * travelScale, wind[1] * travelScale, 0.0F };
					for (unsigned axis = 0; axis < 3; ++axis)
						g.start[axis] -= g.velocity[axis] * (0.5F * g.duration);
				}
				countdown = 60.0F / std::clamp(settings.frequency, 0.1F, 6.0F) * Jitter();
			}
			for (auto& g : gusts) {
				if (g.age >= g.duration)
					continue;
				const float end = std::min(g.age + dt, g.duration);
				const float phase = 2.0F * std::numbers::pi_v<float> / g.duration;
				const float integral = 0.5F * ((end - g.age) - (std::sin(phase * end) - std::sin(phase * g.age)) / phase);
				const float rise = 0.5F * (std::cos(phase * std::min(g.age, 0.5F * g.duration)) -
											  std::cos(phase * std::min(end, 0.5F * g.duration)));
				const float damping = halfLife > 0.0F ? std::numbers::ln2_v<float> / halfLife : 0.0F;
				const float acceleration = g.strength * std::max(rise + damping * integral, 0.0F) / dt;
				auto& sample = samples[count++];
				sample.radius = g.radius;
				sample.kind = g.kind;
				for (unsigned axis = 0; axis < 3; ++axis) {
					sample.position[axis] = g.start[axis] + g.velocity[axis] * (0.5F * (g.age + end));
					sample.acceleration[axis] = g.force[axis] * acceleration;
				}
				g.age = end;
			}
			return { samples.data(), count };
		}

	private:
		struct Gust
		{
			std::array<float, 3> start{}, velocity{}, force{};
			float age{}, duration{}, radius{}, strength{};
			Kind kind{};
		};
		float Random() { return std::generate_canonical<float, 24>(random); }
		float Jitter() { return 0.8F + 0.4F * Random(); }
		std::minstd_rand random{ 7193 };
		std::array<Gust, kCapacity> gusts{};
		std::array<Sample, kCapacity> samples{};
		float countdown{};
		unsigned count{};
		unsigned remainingKinds{};
	};
}
