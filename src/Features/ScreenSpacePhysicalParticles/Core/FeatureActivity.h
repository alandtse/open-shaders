#pragma once

#include "IdleTracker.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <span>

namespace ScreenSpacePhysicalParticles::Core
{
	/** @brief What a feature's particles need from the runtime; each mask holds one bit per registered id. */
	struct ParticleUses
	{
		std::uint32_t renderClasses{};
		std::uint32_t eventRoutes{};
		std::uint32_t persistentLists{};
		bool wind{};

		constexpr ParticleUses& operator|=(const ParticleUses& a_other) noexcept
		{
			renderClasses |= a_other.renderClasses;
			eventRoutes |= a_other.eventRoutes;
			persistentLists |= a_other.persistentLists;
			wind |= a_other.wind;
			return *this;
		}
	};

	/** @brief Times how long every user of a render class, event route or persistent list has provably had no particles. */
	template <std::size_t FeatureCount>
	class FeatureActivity
	{
	public:
		using RequestEpochs = std::array<std::uint32_t, FeatureCount>;

		/** @brief Records that a feature may gain particles this frame. */
		void Request(std::uint32_t a_feature, const ParticleUses& a_uses) noexcept
		{
			if (a_feature >= FeatureCount)
				return;
			++requestEpochs[a_feature];
			uses[a_feature] |= a_uses;
		}

		/** @brief The epochs to keep with a counter readback submitted after this frame's requests. */
		[[nodiscard]] const RequestEpochs& Epochs() const noexcept { return requestEpochs; }

		/** @brief Records the live particles per feature that a readback saw. */
		void Observe(const RequestEpochs& a_epochs, std::span<const std::uint32_t, FeatureCount> a_live) noexcept
		{
			for (std::size_t feature = 0; feature < FeatureCount; ++feature)
				trackers[feature].Observe(a_epochs[feature], a_live[feature] == 0);
		}

		/** @brief Advances every feature's empty time; call once per frame after its requests. */
		void Advance(float a_deltaTime) noexcept
		{
			for (std::size_t feature = 0; feature < FeatureCount; ++feature)
				trackers[feature].Advance(requestEpochs[feature], false, a_deltaTime);
		}

		/** @brief Seconds since the last particle that uses an id; zero while one may be alive, infinity when none was ever requested. */
		[[nodiscard]] double EmptySeconds(std::uint32_t ParticleUses::* a_kind, std::uint32_t a_id) const noexcept
		{
			return EmptySeconds([&](const ParticleUses& a_uses) { return ((a_uses.*a_kind >> a_id) & 1U) != 0; });
		}

		/** @brief Seconds since the last particle that wind can move. */
		[[nodiscard]] double WindEmptySeconds() const noexcept
		{
			return EmptySeconds([](const ParticleUses& a_uses) { return a_uses.wind; });
		}

		void Reset() noexcept { *this = {}; }

	private:
		template <class Predicate>
		[[nodiscard]] double EmptySeconds(Predicate a_isUser) const noexcept
		{
			auto seconds = std::numeric_limits<double>::infinity();
			for (std::size_t feature = 0; feature < FeatureCount; ++feature)
				if (a_isUser(uses[feature]))
					seconds = std::min(seconds, trackers[feature].EmptySeconds());
			return seconds;
		}

		std::array<IdleTracker, FeatureCount> trackers{};
		std::array<ParticleUses, FeatureCount> uses{};
		RequestEpochs requestEpochs{};
	};
}
