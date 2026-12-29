#pragma once

#include "IlluminationFirePolicy.h"

#include "../../../package/Shaders/Common/IlluminationFirePulse.hlsli"

#include <vector>

namespace DX12
{
	/** @brief Match visible flames to the next world pass's consolidated light records. */
	class FireLighting
	{
	public:
		/** @brief Store numerical bounds only. Opaque lighting precedes translucent flame discovery. */
		void Record(std::span<const FireSource> sources, uint32_t frame, uint32_t scope, uintptr_t scene)
		{
			if (observedScope != scope || observedScene != scene) {
				previous.clear();
				current.clear();
			}
			observedFrame = frame;
			observedScope = scope;
			observedScene = scene;
			emitters.clear();
			maxReach = 0;
			for (const auto& source : sources) {
				const auto& p = source.baseHeight;
				const bool candle = source.tintCandle.w < 0;
				const float3 base{ p.x, p.y, p.z };
				constexpr float kLightHeight = 0.45f;
				constexpr float kMinReach = 24.0f, kMaxReach = 110.0f, kCandleReach = 12.0f;
				const float reach = candle ? kCandleReach : std::clamp(p.w, kMinReach, kMaxReach);
				emitters.push_back({ { p.x, p.y, p.z + kLightHeight * p.w }, 1.0f / (reach * reach),
					FirePulse::Phase(base), std::abs(source.tintCandle.w), candle });
				maxReach = std::max(maxReach, reach);
			}
			std::ranges::sort(emitters, {}, [](const Emitter& e) { return e.center.x; });
		}

		/** @brief Advance the emission clock even when the light inventory is reused. */
		bool Begin(uint32_t frame, uint32_t scope, uintptr_t scene, float seconds)
		{
			if (scope != observedScope || scene != observedScene || !std::isfinite(seconds)) {
				emitters.clear();
				previous.clear();
				current.clear();
				return false;
			}
			if (frame - observedFrame != 1u)
				emitters.clear();
			if (frame != lightingFrame) {
				previous.clear();
				if (frame - lightingFrame == 1u) {
					previous.swap(current);
					std::ranges::sort(previous, {}, &Match::identity);
				}
				lightingFrame = frame;
			}
			current.clear();
			time = seconds;
			return !emitters.empty() || !previous.empty();
		}

		/** @brief Keep a stationary light pulsing outside the camera frustum while it remains in the inventory. */
		[[nodiscard]] float Gain(float3 position, float3 color, bool spot, bool hasFireTraits, uint64_t identity = 0)
		{
			if (spot || color.x <= 0 || color.x < color.y || color.x < color.z || !Util::IsFinite(position))
				return 1.0f;
			constexpr float kWarmBlueRatio = 0.82f;
			if (!hasFireTraits && color.z > kWarmBlueRatio * color.x)
				return 1.0f;
			const Emitter* nearest = nullptr;
			constexpr float kCoreRadiusSq = 0.36f;
			const float limit = hasFireTraits ? 1.0f : kCoreRadiusSq;
			float closest = limit;
			const auto first = std::ranges::lower_bound(emitters, position.x - maxReach, {}, [](const Emitter& e) { return e.center.x; });
			for (auto it = first; it != emitters.end() && it->center.x <= position.x + maxReach; ++it) {
				const float d = (position - it->center).LengthSquared() * it->inverseReachSq;
				if (d < closest) {
					closest = d;
					nearest = &*it;
				}
			}
			Match match;
			if (nearest) {
				const float weight = std::min(1.0f, (1.0f - closest / limit) / (1.0f - kCoreRadiusSq));
				match = { identity, position, nearest->phase, nearest->opacity * weight, nearest->candle };
			} else {
				if (!identity || previous.empty())
					return 1.0f;
				const auto it = std::ranges::lower_bound(previous, identity, {}, &Match::identity);
				constexpr float kStationaryTolerance = 4.0f;
				if (it == previous.end() || it->identity != identity ||
					(position - it->position).LengthSquared() > kStationaryTolerance * kStationaryTolerance)
					return 1.0f;
				match = *it;
			}
			if (identity)
				current.push_back(match);
			return 1.0f + (FirePulse::Gain(time, match.phase, match.candle) - 1.0f) * match.weight;
		}

	private:
		struct Emitter
		{
			float3 center;
			float inverseReachSq, phase, opacity;
			bool candle;
		};
		struct Match
		{
			uint64_t identity;
			float3 position;
			float phase, weight;
			bool candle;
		};
		std::vector<Match> previous, current;
		uint32_t lightingFrame = 0;
		float time = 0;
		std::vector<Emitter> emitters;
		uintptr_t observedScene = 0;
		uint32_t observedFrame = 0, observedScope = 0;
		float maxReach = 0;
	};
}
