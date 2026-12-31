#pragma once

#include "Utils/MathUtils.h"

#include "../../../package/Shaders/Common/IlluminationFireSource.hlsli"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

namespace DX12
{
	struct FireVolume
	{
		float3 base{};
		float height = 0;
		float opacity = 0;
	};

	/** @brief Bound a compact static flame without converting whole chandeliers or wall sheets into one plume. */
	[[nodiscard]] inline FireVolume StaticFireVolume(float3 center, float radius, float scale, bool candle)
	{
		constexpr float kMaxCandleRadius = 8.0f, kMaxSheetRadius = 48.0f;
		constexpr float kHeightPerRadius = 1.6f;
		const float limit = candle ? kMaxCandleRadius : kMaxSheetRadius;
		if (!Util::IsFinite(center) || !Util::AreFinite(radius, scale) || scale <= 0 ||
			radius <= Util::kMinimumBoundRadius || radius > limit * scale)
			return {};
		const float height = radius * kHeightPerRadius;
		center.z -= height * 0.5f;
		return { center, height, 1.0f };
	}

	/** @brief Reduce live particles to a plume anchored at their emitter, independent of billboard rotation. */
	class FireParticles
	{
	public:
		explicit FireParticles(float3 origin) : base(origin) {}

		/** @brief Keep the settled prefix when the engine has appended births awaiting simulation. */
		[[nodiscard]] static constexpr uint32_t ActiveCount(uint32_t active, uint32_t stored, uint32_t capacity,
			uint32_t pending, uint32_t pendingBase)
		{
			constexpr uint32_t kMaxLiveParticles = 128;
			if (active > capacity || stored > capacity || (pending && (pendingBase >= capacity || pending > capacity - pendingBase)))
				return 0;
			const uint32_t count = std::min(active, stored);
			const uint32_t settled = pending ? std::min(count, pendingBase) : count;
			return settled <= kMaxLiveParticles ? settled : 0;
		}

		/** @brief Use the birth radius for size so aging particles do not move the fuel bed or pump its height. */
		void Sample(float3 position, float radius, float size, float alpha, float age, float lifetime)
		{
			if (!Util::IsFinite(position) || !Util::AreFinite(radius, size, alpha, age, lifetime) ||
				radius <= Util::kMinimumBoundRadius || size <= 0 || age < 0 || age >= lifetime)
				return;
			alpha = std::clamp(alpha, 0.0f, 1.0f);
			constexpr float kMaxTravelRadii = 4.0f;
			const float reach = kMaxTravelRadii * radius;
			if ((position - base).LengthSquared() > reach * reach) {
				distantAlpha += alpha;
				return;
			}
			sumRadius += radius;
			sumAlpha += alpha;
			++count;
		}

		/** @brief Reject empty or dispersed systems so their original draw can proceed. */
		[[nodiscard]] FireVolume Resolve(bool candle) const
		{
			if (!count || sumAlpha <= distantAlpha || !Util::IsFinite(base))
				return {};
			constexpr float kCandleHeightPerRadius = 2.8f, kFlameHeightPerRadius = 2.2f;
			const float height = sumRadius / float(count) * (candle ? kCandleHeightPerRadius : kFlameHeightPerRadius);
			return { base, height, std::min(sumAlpha, 1.0f) };
		}

	private:
		float3 base;
		float sumRadius = 0, sumAlpha = 0, distantAlpha = 0;
		uint32_t count = 0;
	};

	/** @brief Fixed per-frame storage. A duplicate is covered even when no more distinct sources fit. */
	template <uint32_t Capacity>
	class FireBatch
	{
	public:
		void Clear() { count = 0; }
		[[nodiscard]] std::span<const FireSource> Get() const { return { sources.data(), count }; }

		/** @brief Return true only if this draw is represented by a submitted volume. */
		[[nodiscard]] bool Add(uintptr_t identity, const FireVolume& volume, float3 tint, bool candle)
		{
			constexpr float kMaxHeight = 512.0f;
			if (!identity || !Util::IsFinite(volume.base) || !Util::IsFinite(tint) ||
				!Util::AreFinite(volume.height, volume.opacity) || volume.height <= Util::kMinimumBoundRadius ||
				volume.height > kMaxHeight || volume.opacity <= 0 || std::max({ tint.x, tint.y, tint.z }) <= 0)
				return false;
			const float opacity = std::min(volume.opacity, 1.0f);
			const FireSource source{ { volume.base.x, volume.base.y, volume.base.z, volume.height },
				{ tint.x, tint.y, tint.z, candle ? -opacity : opacity } };
			for (uint32_t i = 0; i < count; ++i) {
				if (identities[i] == identity)
					return true;
				auto& prior = sources[i];
				if ((prior.tintCandle.w < 0) != candle)
					continue;
				const auto& p = prior.baseHeight;
				constexpr float kCandleTolerance = 0.05f, kClusterFraction = 0.22f;
				const float join = candle ? kCandleTolerance : kClusterFraction * std::max(p.w, volume.height);
				if ((volume.base - float3(p.x, p.y, p.z)).LengthSquared() <= join * join) {
					if (volume.height > p.w)
						prior = source;
					return true;
				}
			}
			if (count == Capacity)
				return false;
			identities[count] = identity;
			sources[count++] = source;
			return true;
		}

	private:
		std::array<FireSource, Capacity> sources{};
		std::array<uintptr_t, Capacity> identities{};
		uint32_t count = 0;
	};
}
