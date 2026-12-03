#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <span>
#include <vector>

namespace DX12Native
{
	inline constexpr uint32_t kLegacyRuntimeUnificationRadius = 64;
	inline constexpr uint32_t kLegacyPreparedExclusionRadius = 128;
	inline constexpr uint32_t kDefaultRuntimeUnificationRadius = 128;
	inline constexpr uint32_t kDefaultPreparedExclusionRadius = 256;
	inline constexpr uint32_t kFullShadowRadiusMax = 512;
	inline constexpr uint32_t kFullShadowRadiusStep = 4;

	/** @brief Quantize the full-shadow spatial controls in game units. */
	inline uint32_t SanitizeFullShadowRadius(uint32_t radius)
	{
		return (std::min(radius, kFullShadowRadiusMax) + kFullShadowRadiusStep / 2) /
		       kFullShadowRadiusStep * kFullShadowRadiusStep;
	}

	template <class Light>
	bool SamePreparedShadowLight(const Light& a, const Light& b)
	{
		return a.referenceID == b.referenceID && a.flags == b.flags &&
		       a.position.x == b.position.x && a.position.y == b.position.y && a.position.z == b.position.z &&
		       a.color.x == b.color.x && a.color.y == b.color.y && a.color.z == b.color.z &&
		       a.radius == b.radius && a.fade == b.fade && a.emitterRadius == b.emitterRadius &&
		       a.falloffExponent == b.falloffExponent;
	}

	namespace FullShadowDetail
	{
		using Cell = std::array<int64_t, 3>;

		// Choose one complete effective RGB emission, never sum channels across lights.
		// Luminance uses the same weights as the native packed-emitter ABI.
		struct PeakEmission
		{
			double strength = -1.0;
			std::array<double, 3> rgb{};
			/** @brief The index passed with the strongest emission considered so far. */
			size_t source = 0;

			template <class Color>
			double Consider(const Color& color, float emissionFade, size_t index = 0)
			{
				const double fade = std::max(0.0f, emissionFade);
				const std::array<double, 3> value{ std::max(0.0f, color.x) * fade,
					std::max(0.0f, color.y) * fade, std::max(0.0f, color.z) * fade };
				const double weight = .2126 * value[0] + .7152 * value[1] + .0722 * value[2];
				if (weight > strength) {
					strength = weight;
					rgb = value;
					source = index;
				}
				return weight;
			}

			template <class Light>
			double Consider(const Light& light)
			{
				return Consider(light.color, light.fade);
			}

			template <class Light>
			void Apply(Light& light) const
			{
				const auto toFloat = [](double value) { return float(std::min(value, double(std::numeric_limits<float>::max()))); };
				light.color.x = toFloat(rgb[0]);
				light.color.y = toFloat(rgb[1]);
				light.color.z = toFloat(rgb[2]);
				light.fade = 1.0f;
			}
		};

		/** @brief Narrows the peak to the first member whose identity is `held`; false leaves it as it was. */
		template <class Members, class Read>
		bool HoldPeak(PeakEmission& peak, uint64_t held, const Members& members, const Read& read)
		{
			for (const size_t index : members) {
				const auto [identity, color, fade] = read(index);
				if (identity != held)
					continue;
				peak = {};
				peak.Consider(color, fade, index);
				return true;
			}
			return false;
		}

		template <class Position>
		Cell CellOf(const Position& p, uint32_t radius)
		{
			const auto axis = [radius](float v) {
				constexpr double limit = double(std::numeric_limits<int64_t>::max() / 2);
				return int64_t(std::clamp(std::floor(double(v) / radius), -limit, limit));
			};
			return { axis(p.x), axis(p.y), axis(p.z) };
		}

		template <class Position>
		double DistanceSquared(const Position& a, const Position& b)
		{
			const double x = double(a.x) - b.x, y = double(a.y) - b.y, z = double(a.z) - b.z;
			return x * x + y * y + z * z;
		}

		template <class Position>
		bool Within(const Position& a, const Position& b, uint32_t radius)
		{
			return DistanceSquared(a, b) <= double(radius) * radius;
		}

		template <class Light>
		class SpatialIndex
		{
		public:
			explicit SpatialIndex(uint32_t a_radius) : radius(a_radius) {}

			void Add(const Light& light, size_t index)
			{
				buckets[CellOf(light.position, radius)].push_back(index);
			}

			template <class Visitor>
			void Visit(const Light& light, Visitor&& visitor) const
			{
				const auto cell = CellOf(light.position, radius);
				for (int z = -1; z <= 1; ++z)
					for (int y = -1; y <= 1; ++y)
						for (int x = -1; x <= 1; ++x) {
							const auto it = buckets.find({ cell[0] + x, cell[1] + y, cell[2] + z });
							if (it != buckets.end())
								for (const auto index : it->second)
									if (visitor(index))
										return;
						}
			}

		private:
			uint32_t radius;
			std::map<Cell, std::vector<size_t>> buckets;
		};

		template <class Light>
		bool FinitePosition(const Light& light)
		{
			return std::isfinite(light.position.x) && std::isfinite(light.position.y) && std::isfinite(light.position.z);
		}
	}

	/** @brief Source ordinals for re-evaluating a spatial grouping with live radiance. */
	struct FullShadowGrouping
	{
		std::vector<std::vector<size_t>> preparedRuntime;
		std::vector<std::vector<size_t>> runtimeGroups;
	};

	/** @brief Preserve prepared authority; merge remaining same-owner runtime emitters around deterministic anchors. */
	template <class Light>
	std::vector<Light> ConsolidateFullShadowLights(std::span<const Light> prepared,
		std::span<const Light> runtime, uint32_t unifyRadius, uint32_t excludeRadius, bool includePreparedNeighbors = false, FullShadowGrouping* grouping = nullptr)
	{
		using namespace FullShadowDetail;
		if (grouping) {
			grouping->preparedRuntime.assign(prepared.size(), {});
			grouping->runtimeGroups.clear();
		}
		std::vector<size_t> sourceOrdinals;
		if (grouping)
			sourceOrdinals.reserve(runtime.size());
		std::vector<Light> result(prepared.begin(), prepared.end());
		result.reserve(prepared.size() + runtime.size());
		SpatialIndex<Light> preparedIndex(excludeRadius);
		if (excludeRadius)
			for (size_t i = 0; i < prepared.size(); ++i)
				if (FinitePosition(prepared[i]))
					preparedIndex.Add(prepared[i], i);

		std::vector<Light> candidates;
		candidates.reserve(runtime.size());
		std::vector<const Light*> ordered;
		ordered.reserve(runtime.size());
		for (const auto& light : runtime)
			if (FinitePosition(light))
				ordered.push_back(&light);
		std::ranges::sort(ordered, {}, [](const Light* light) { return light->runtimeIdentity; });
		std::vector<PeakEmission> peaks(includePreparedNeighbors ? prepared.size() : 0);
		std::vector<bool> absorbed(peaks.size(), false);
		for (size_t i = 0; i < peaks.size(); ++i)
			peaks[i].Consider(prepared[i]);
		for (const auto* source : ordered) {
			const auto& light = *source;
			size_t nearest = prepared.size();
			double nearestDistance = double(excludeRadius) * excludeRadius;
			if (excludeRadius)
				preparedIndex.Visit(light, [&](size_t i) {
					const double distance = DistanceSquared(light.position, prepared[i].position);
					if (distance < nearestDistance || (distance == nearestDistance && i < nearest)) {
						nearest = i;
						nearestDistance = distance;
					}
					return nearest != prepared.size() && !includePreparedNeighbors;
				});
			if (nearest == prepared.size()) {
				candidates.push_back(light);
				if (grouping)
					sourceOrdinals.push_back(size_t(source - runtime.data()));
			} else if (includePreparedNeighbors) {
				if (grouping)
					grouping->preparedRuntime[nearest].push_back(size_t(source - runtime.data()));
				peaks[nearest].Consider(light);
				absorbed[nearest] = true;
			}
		}
		for (size_t i = 0; i < peaks.size(); ++i)
			if (absorbed[i])
				peaks[i].Apply(result[i]);
		if (!unifyRadius) {
			if (grouping)
				for (auto ordinal : sourceOrdinals) grouping->runtimeGroups.push_back({ ordinal });
			result.insert(result.end(), candidates.begin(), candidates.end());
			return result;
		}

		SpatialIndex<Light> runtimeIndex(unifyRadius);
		for (size_t i = 0; i < candidates.size(); ++i)
			if (candidates[i].referenceID)
				runtimeIndex.Add(candidates[i], i);

		std::vector<bool> consumed(candidates.size(), false);
		std::vector<size_t> members;
		for (size_t i = 0; i < candidates.size(); ++i) {
			if (consumed[i])
				continue;
			const auto& anchor = candidates[i];
			auto merged = anchor;
			consumed[i] = true;
			members.clear();
			members.push_back(i);
			if (anchor.referenceID)
				runtimeIndex.Visit(anchor, [&](size_t j) {
					if (!consumed[j] && candidates[j].referenceID == anchor.referenceID &&
						Within(anchor.position, candidates[j].position, unifyRadius)) {
						consumed[j] = true;
						members.push_back(j);
					}
					return false;
				});
			if (members.size() > 1) {
				std::ranges::sort(members);
				PeakEmission peak;
				double weightSum = 0;
				double x = 0, y = 0, z = 0, plainX = 0, plainY = 0, plainZ = 0;
				for (const auto j : members) {
					const auto& source = candidates[j];
					const double weight = peak.Consider(source);
					weightSum += weight;
					x += weight * source.position.x;
					y += weight * source.position.y;
					z += weight * source.position.z;
					plainX += source.position.x;
					plainY += source.position.y;
					plainZ += source.position.z;
					merged.radius = std::max(merged.radius, source.radius);
					merged.emitterRadius = std::max(merged.emitterRadius, source.emitterRadius);
				}
				peak.Apply(merged);
				const double count = double(members.size());
				merged.position.x = float(weightSum > 0 ? x / weightSum : plainX / count);
				merged.position.y = float(weightSum > 0 ? y / weightSum : plainY / count);
				merged.position.z = float(weightSum > 0 ? z / weightSum : plainZ / count);
				merged.unifiedCount = uint32_t(members.size());
			}
			if (grouping) {
				auto& group = grouping->runtimeGroups.emplace_back();
				group.reserve(members.size());
				for (auto member : members) group.push_back(sourceOrdinals[member]);
			}
			result.push_back(merged);
		}
		return result;
	}
}
