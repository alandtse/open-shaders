#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ScreenSpacePhysicalParticles::Native
{
	// rect is U offset/extent, V offset/extent; transform is U/V offset, U/V scale.
	inline bool TransformAtlasRect(std::array<float, 4>& rect, const std::array<float, 4>& transform)
	{
		for (float value : transform)
			if (!std::isfinite(value))
				return false;
		rect = { rect[0] * transform[2] + transform[0], rect[1] * transform[2],
			rect[2] * transform[3] + transform[1], rect[3] * transform[3] };
		return std::all_of(rect.begin(), rect.end(), [](float value) { return std::isfinite(value); });
	}

	struct AtlasAnimation
	{
		std::uint32_t enabled{}, endFrame{};
		float loopStart{}, loopFudge{};
	};
	static_assert(sizeof(AtlasAnimation) == 16);

	inline bool ReadAtlasAnimation(const void* modifier, std::uint32_t atlasCount, AtlasAnimation& result)
	{
		std::array<float, 7> fields{};
		std::memcpy(fields.data(), static_cast<const std::byte*>(modifier) + 0x30, sizeof(fields));
		for (float value : fields)
			if (!std::isfinite(value) || value < 0)
				return false;
		const auto [start, startFudge, end, loop, loopFudge, count, countFudge] = fields;
		if (atlasCount == 0 || atlasCount > 256 || end >= atlasCount || start > end ||
			start + startFudge > atlasCount || loop > end || loop + loopFudge > std::floor(end) + 1 ||
			count + countFudge > 65536)
			return false;
		result = { 1, static_cast<std::uint32_t>(end), loop, loopFudge };
		return true;
	}

	inline bool SnapshotAtlasAnimation(const AtlasAnimation& animation, std::uint32_t nativeState,
		float random01, std::uint32_t& atlasAlpha, std::uint32_t& atlasState)
	{
		atlasState = 0;
		if (!animation.enabled)
			return true;
		// Update stores signed previous normalized-age step at 1C and randomized count at 1E.
		const auto lastStep = nativeState & 65535u;
		if (lastStep == 65535u)
			return false;
		const auto loop = std::min(animation.endFrame, static_cast<std::uint32_t>(
														   animation.loopStart + std::clamp(random01, 0.0F, 1.0F) * animation.loopFudge));
		atlasAlpha = (atlasAlpha & 65535u) | (nativeState & 0xFFFF0000u);
		atlasState = lastStep | (loop << 16);
		return true;
	}

	inline std::uint32_t EvaluateAtlasFrame(const AtlasAnimation& animation, std::uint32_t atlasAlpha,
		std::uint32_t atlasState, float normalizedAge)
	{
		std::uint32_t frame = atlasAlpha & 255u;
		if (!animation.enabled)
			return frame;
		const auto step = static_cast<std::uint32_t>(std::clamp(normalizedAge, 0.0F, 1.0F) * (atlasAlpha >> 16));
		const auto lastStep = atlasState & 65535u;
		const auto advanced = std::max(step, lastStep) - lastStep;
		const auto firstWrap = frame <= animation.endFrame ? animation.endFrame - frame + 1 : 1;
		if (advanced < firstWrap)
			return frame + advanced;
		const auto loop = std::min((atlasState >> 16) & 255u, animation.endFrame);
		return loop + (advanced - firstWrap) % (animation.endFrame - loop + 1);
	}
}
