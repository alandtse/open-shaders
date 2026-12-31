#pragma once

#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace DX12
{
	/** @brief Keep each tree species at tile resolution even when they share one distant-tree atlas. */
	struct IlluminationCrop
	{
		static constexpr size_t kDigits = sizeof(uint16_t) * 2;
		static constexpr size_t kSuffix = 1 + 4 * kDigits;
		static constexpr std::string_view kMaskSuffix = "|m";
		static constexpr std::string_view kResponseSuffix = "|r";
		static constexpr std::string_view kGlowSuffix = "|e";
		static constexpr std::string_view kNormalSuffix = "|n";
		static constexpr std::string_view kHeightSuffix = "|h";
		static constexpr std::string_view kFeatureSuffix = "|f";
		static constexpr size_t kGrassSuffix = 2 + sizeof(uint32_t) * 2;
		float grassThreshold = 0;
		bool alphaWeighted = false;
		bool mask = false, response = false, normal = false, height = false, feature = false, glow = false;

		[[nodiscard]] bool Linear() const { return response || normal || height || feature; }
		std::array<uint16_t, 4> bounds{ 0, 0, UINT16_MAX, UINT16_MAX };

		/** @brief Split the internal cache suffix before validation and resource lookup. */
		bool Parse(std::string_view& path)
		{
			*this = {};
			const auto delimiter = path.find('|');
			if (delimiter == std::string_view::npos)
				return true;
			const auto suffix = path.substr(delimiter);
			if (delimiter && (suffix == kMaskSuffix || suffix == kResponseSuffix || suffix == kNormalSuffix ||
				suffix == kHeightSuffix || suffix == kFeatureSuffix || suffix == kGlowSuffix)) {
				normal = suffix == kNormalSuffix;
				height = suffix == kHeightSuffix;
				feature = suffix == kFeatureSuffix;
				glow = suffix == kGlowSuffix;
				mask = suffix == kMaskSuffix;
				response = suffix == kResponseSuffix;
				path = path.substr(0, delimiter);
				return true;
			}
			alphaWeighted = true;
			if (delimiter && path.size() - delimiter == kGrassSuffix && path[delimiter + 1] == 'g') {
				const auto end = path.data() + path.size();
				uint32_t value{};
				const auto parsed = std::from_chars(path.data() + delimiter + 2, end, value, 16);
				grassThreshold = std::bit_cast<float>(value);
				if (parsed.ec != std::errc{} || parsed.ptr != end || !(grassThreshold > 0 && grassThreshold <= 1))
					return false;
				path = path.substr(0, delimiter);
				return true;
			}
			if (!delimiter || path.size() - delimiter != kSuffix)
				return false;
			const auto* first = path.data() + delimiter + 1;
			for (auto& value : bounds) {
				const auto end = first + kDigits;
				const auto parsed = std::from_chars(first, end, value, 16);
				if (parsed.ec != std::errc{} || parsed.ptr != end)
					return false;
				first = end;
			}
			path = path.substr(0, delimiter);
			return bounds[0] < bounds[2] && bounds[1] < bounds[3];
		}

		/** @brief Round one normalized crop edge to a pixel boundary in this mip. */
		[[nodiscard]] size_t Edge(size_t index, size_t extent) const
		{
			return (size_t(bounds[index]) * extent + UINT16_MAX / 2) / UINT16_MAX;
		}
	};

	/** @brief Tag non-PBR grass for the same mip-zero atlas test as RunGrass. */
	[[nodiscard]] inline std::string IlluminationGrassKey(const std::string& path, float threshold)
	{
		if (path.empty() || path.contains('|') || !(threshold > 0 && threshold <= 1))
			return path;
		return std::format("{}|g{:08x}", path, std::bit_cast<uint32_t>(threshold));
	}

	/** @brief Keep the encoded role out of the filename while separating fallback and channel semantics. */
	[[nodiscard]] inline std::string IlluminationMapKey(const std::string& path, std::string_view suffix)
	{
		return path.empty() ? std::string{} : path.substr(0, path.find('|')).append(suffix);
	}

	/** @brief Tag the texture whose alpha marks the opaque bars of a window. */
	[[nodiscard]] inline std::string IlluminationMaskKey(const std::string& path)
	{
		return IlluminationMapKey(path, IlluminationCrop::kMaskSuffix);
	}

	/** @brief Distinguish linear RMAOS data from sRGB colors and alpha masks in the shared DDS cache. */
	[[nodiscard]] inline std::string IlluminationResponseKey(const std::string& path)
	{
		return IlluminationMapKey(path, IlluminationCrop::kResponseSuffix);
	}

	/** @brief Encode a validated normalized atlas rectangle alongside its diffuse texture path. */
	[[nodiscard]] inline std::string IlluminationCropKey(const std::string& path, float minU, float minV, float maxU, float maxV)
	{
		if (path.contains('|'))
			return path;
		if (path.empty() || !(minU >= 0 && minV >= 0 && maxU <= 1 && maxV <= 1 && minU < maxU && minV < maxV))
			return {};
		const auto pack = [](float edge) { return uint16_t(std::lround(edge * UINT16_MAX)); };
		if (pack(minU) == pack(maxU) || pack(minV) == pack(maxV))
			return {};
		return std::format("{}|{:04x}{:04x}{:04x}{:04x}", path, pack(minU), pack(minV), pack(maxU), pack(maxV));
	}
}
