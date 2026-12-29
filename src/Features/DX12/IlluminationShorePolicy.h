#pragma once

#include "Utils/MathUtils.h"

#include "../../../package/Shaders/Common/NativeShoreWave.hlsli"

#include <algorithm>
#include <array>
#include <cmath>

namespace DX12
{
	/** @brief Small world-space footprints shared by water geometry and reflection receivers. */
	struct ShoreBatch
	{
		float4 controls{};
		std::array<ShorePlacement, kShoreCount> sources{};

		/** @brief Keep the closest placements without retaining pointers to animated scene objects. */
		bool Add(float3 base, float scale, float2 axis, bool curved, float3 eye)
		{
			if (!Util::IsFinite(base) || !Util::IsFinite(eye) || !Util::AreFinite(scale, axis.x, axis.y) ||
				scale <= Util::kNearZeroScaleEpsilon || axis.LengthSquared() <= Util::kNearZeroScaleEpsilon)
				return false;
			axis.Normalize();
			const ShorePlacement source{ { base.x, base.y, base.z, scale }, { axis.x, axis.y, curved ? 1.f : 0.f, 0 } };
			const auto distance = [eye](const ShorePlacement& placement) {
				const auto& p = placement.baseScale;
				return (float3(p.x, p.y, p.z) - eye).LengthSquared();
			};
			const auto count = uint32_t(controls.x);
			uint32_t farthest = 0;
			for (uint32_t i = 0; i < count; ++i) {
				if (sources[i].baseScale == source.baseScale && sources[i].rotation == source.rotation)
					return true;
				if (distance(sources[i]) > distance(sources[farthest]))
					farthest = i;
			}
			if (count < sources.size()) {
				sources[count] = source;
				controls.x += 1;
			} else if (distance(source) < distance(sources[farthest])) {
				sources[farthest] = source;
			}
			return true;
		}
	};
	static_assert(sizeof(ShoreBatch) == (1 + 2 * kShoreCount) * sizeof(float4));
}
