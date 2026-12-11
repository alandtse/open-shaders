// SPDX-License-Identifier: LGPL-3.0-or-later
// See COPYING.LESSER and API.md ("Consumer licensing").

#pragma once

#include <cstdint>
#include <type_traits>

namespace CSPluginAPI
{
	inline constexpr uint32_t CSWindMaximumBatchSize = 16384;

	/** @brief ABI-stable three-component vector used for positions and wind responses. */
	struct WindVector
	{
		float x{};
		float y{};
		float z{};
	};

	/** @brief Decomposed wind velocities sampled from one published simulation frame. */
	struct WindSample
	{
		WindVector baseVelocity{};
		WindVector gustVelocity{};
		WindVector transientVelocity{};
		WindVector finalVelocity{};
		float ambientGust{};
		float transientIntensity{};
		uint64_t frameId{};
	};
	static_assert(sizeof(WindVector) == 12);
	static_assert(sizeof(WindSample) == 64);
	static_assert(std::is_standard_layout_v<WindVector>);
	static_assert(std::is_standard_layout_v<WindSample>);

	/** @brief Visual wind plus wind eligible for an external Havok push.
	 * Native marks a transient whose triggering game event already applies a force. */
	struct WindSampleWithHavokExclusion
	{
		/** @brief Full visual sample, including native-force transients. */
		WindSample wind{};
		/** @brief Base, gust, and non-native transient response; not measured Havok velocity. */
		WindVector windExcludingHavokImpulses{};
	};
	static_assert(sizeof(WindSampleWithHavokExclusion) == 80);
	static_assert(std::is_standard_layout_v<WindSampleWithHavokExclusion>);
}  // namespace CSPluginAPI
