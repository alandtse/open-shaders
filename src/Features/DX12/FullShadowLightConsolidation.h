#pragma once

#include "Utils/MathUtils.h"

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
	/** @brief Default radius for unifying runtime emitters into full shadows. */
	inline constexpr uint32_t kDefaultRuntimeUnificationRadius = 128;
	/** @brief Default radius for excluding prepared emitters from runtime groups. */
	inline constexpr uint32_t kDefaultPreparedExclusionRadius = 128;
	/** @brief Maximum full-shadow spatial control radius. */
	inline constexpr uint32_t kFullShadowRadiusMax = 512;
	/** @brief Quantization step for full-shadow spatial controls. */
	inline constexpr uint32_t kFullShadowRadiusStep = 4;

	/** @brief Quantizes a full-shadow radius to the supported step and maximum. */
	inline uint32_t SanitizeFullShadowRadius(uint32_t radius)
	{
		return (std::min(radius, kFullShadowRadiusMax) + kFullShadowRadiusStep / 2) /
		       kFullShadowRadiusStep * kFullShadowRadiusStep;
	}

	/** @brief Reports whether two prepared shadow lights have identical authored values. */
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
		/** @brief Three-dimensional spatial cell coordinate. */
		using Cell = std::array<int64_t, 3>;

		/** @brief Tracks the strongest emitter of a full-shadow group. */
		struct PeakEmission
		{
			double strength = -1.0;
			std::array<double, 3> rgb{};
			// The winner's own fade, kept apart from `rgb`: shaders decode an authored colour before fade scales it.
			double fade = 1.0;
			size_t source = 0;

			/** @brief Considers one emitter colour and fade and keeps it when strongest. */
			template <class Color>
			double Consider(const Color& color, float emissionFade, size_t index = 0)
			{
				const double value = std::max(0.0f, emissionFade);
				const std::array<double, 3> authored{ std::max(0.0f, color.x), std::max(0.0f, color.y), std::max(0.0f, color.z) };
				const double weight = (Util::kRec709LuminanceRed * authored[0] + Util::kRec709LuminanceGreen * authored[1] + Util::kRec709LuminanceBlue * authored[2]) * value;
				if (weight > strength) {
					strength = weight;
					rgb = authored;
					fade = value;
					source = index;
				}
				return weight;
			}

			/** @brief Considers one light's colour and fade and keeps it when strongest. */
			template <class Light>
			double Consider(const Light& light)
			{
				return Consider(light.color, light.fade);
			}

			/** @brief Writes the peak emitter's colour and fade to a light. */
			template <class Light>
			void Apply(Light& light) const
			{
				const auto toFloat = [](double value) { return float(std::min(value, double(std::numeric_limits<float>::max()))); };
				light.color.x = toFloat(rgb[0]);
				light.color.y = toFloat(rgb[1]);
				light.color.z = toFloat(rgb[2]);
				light.fade = toFloat(fade);
			}
		};

		/** @brief Narrows the peak emission to the first member with the given identity. */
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

		/** @brief Flicker only dims a light, so a steady emission lasts until the light is seen brighter than this factor. */
		inline constexpr double kFlickerRise = 1.01;

		/** @brief Reports whether a steady emission, dimmed by the current distance fade, covers the observed strength. */
		template <class Light>
		bool CoversFlicker(const Light& steady, float dimmer, double observed)
		{
			return PeakEmission{}.Consider(steady.color, steady.fade * dimmer) * kFlickerRise >= observed;
		}

		/** @brief Reuses the held emitter's colour, undimmed fade and radii to suppress flicker, keeping the distance fade live. */
		template <class Light>
		void HoldFlickerEmission(Light& light, const Light& held, float dimmer)
		{
			light.color = held.color;
			light.fade = held.fade * dimmer;
			light.radius = held.radius;
			light.emitterRadius = held.emitterRadius;
		}

		/** @brief Accumulates the emission-weighted centre of a light group. */
		struct WeightedCentre
		{
			double x = 0, y = 0, z = 0, weight = 0;

			/** @brief Adds one member position at the given weight. */
			template <class Position>
			void Add(const Position& position, double memberWeight)
			{
				weight += memberWeight;
				x += memberWeight * position.x;
				y += memberWeight * position.y;
				z += memberWeight * position.z;
			}

			/** @brief Writes the weighted centre to a position, or leaves it when no member emits. */
			template <class Position>
			bool Apply(Position& position) const
			{
				if (weight <= 0)
					return false;
				position = Position{ float(x / weight), float(y / weight), float(z / weight) };
				return true;
			}
		};

		/** @brief Returns the emitter position used for grouping. */
		template <class Member>
		auto GroupPosition(const Member& member)
		{
			return member.flickers || member.prepared ? member.restPosition : member.light.position;
		}

		/** @brief Positions a grouped light at its winner with the winner's reach. */
		template <class Member, class Light>
		void PlaceAtWinner(const Member& winner, Light& light)
		{
			light.position = GroupPosition(winner);
			light.radius = winner.light.radius;
			light.emitterRadius = winner.light.emitterRadius;
		}

		/** @brief Returns the spatial cell containing a position for the given cell size. */
		template <class Position>
		Cell CellOf(const Position& p, uint32_t radius)
		{
			const auto axis = [radius](float v) {
				constexpr double limit = double(std::numeric_limits<int64_t>::max() / 2);
				return int64_t(std::clamp(std::floor(double(v) / radius), -limit, limit));
			};
			return { axis(p.x), axis(p.y), axis(p.z) };
		}

		/** @brief Returns squared distance between two positions. */
		template <class Position>
		double DistanceSquared(const Position& a, const Position& b)
		{
			const double x = double(a.x) - b.x, y = double(a.y) - b.y, z = double(a.z) - b.z;
			return x * x + y * y + z * z;
		}

		/** @brief Reports whether two positions are within the given radius. */
		template <class Position>
		bool Within(const Position& a, const Position& b, uint32_t radius)
		{
			return DistanceSquared(a, b) <= double(radius) * radius;
		}

		/** @brief Buckets lights by spatial cell for nearby lookups. */
		template <class Light>
		class SpatialIndex
		{
		public:
			/** @brief Creates a spatial index with the given cell size. */
			explicit SpatialIndex(uint32_t a_radius) : radius(a_radius) {}

			/** @brief Adds a light to its spatial cell. */
			void Add(const Light& light, size_t index)
			{
				buckets[CellOf(light.position, radius)].push_back(index);
			}

			/** @brief Visits lights in cells surrounding a position. */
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

		/** @brief Reports whether a light's position is finite. */
		template <class Light>
		bool FinitePosition(const Light& light)
		{
			return std::isfinite(light.position.x) && std::isfinite(light.position.y) && std::isfinite(light.position.z);
		}
	}

	/** @brief Grouped prepared-to-runtime and runtime-only light indices. */
	struct FullShadowGrouping
	{
		std::vector<std::vector<size_t>> preparedRuntime;
		std::vector<std::vector<size_t>> runtimeGroups;
	};
}
