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

		// Choose one member's complete authored colour and fade, never sum channels across lights.
		// Luminance uses the same weights as the native packed-emitter ABI.
		struct PeakEmission
		{
			double strength = -1.0;
			std::array<double, 3> rgb{};
			/** @brief The winner's own fade, kept apart from `rgb`: shaders decode an authored colour before fade scales it. */
			double fade = 1.0;
			/** @brief The index passed with the strongest emission considered so far. */
			size_t source = 0;

			template <class Color>
			double Consider(const Color& color, float emissionFade, size_t index = 0)
			{
				const double value = std::max(0.0f, emissionFade);
				const std::array<double, 3> authored{ std::max(0.0f, color.x), std::max(0.0f, color.y), std::max(0.0f, color.z) };
				const double weight = (.2126 * authored[0] + .7152 * authored[1] + .0722 * authored[2]) * value;
				if (weight > strength) {
					strength = weight;
					rgb = authored;
					fade = value;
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
				light.fade = toFloat(fade);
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

		/** @brief Suppress authored flicker/pulse changes without freezing spatial ownership. */
		template <class Light>
		void HoldFlickerEmission(Light& light, const Light& held)
		{
			light.color = held.color;
			light.fade = held.fade;
			light.radius = held.radius;
			light.emitterRadius = held.emitterRadius;
		}

		/** @brief Emission-weighted centre of a light group's members. */
		struct WeightedCentre
		{
			double x = 0, y = 0, z = 0, weight = 0;

			template <class Position>
			void Add(const Position& position, double memberWeight)
			{
				weight += memberWeight;
				x += memberWeight * position.x;
				y += memberWeight * position.y;
				z += memberWeight * position.z;
			}

			/** @brief Writes the centre; false (position untouched) when no member emits. */
			template <class Position>
			bool Apply(Position& position) const
			{
				if (weight <= 0)
					return false;
				position = { float(x / weight), float(y / weight), float(z / weight) };
				return true;
			}
		};

		/** @brief A flickering or prepared member counts at its rest position, any other where it is now. */
		template <class Member>
		auto GroupPosition(const Member& member)
		{
			return member.flickers || member.prepared ? member.restPosition : member.light.position;
		}

		/** @brief Draws a prepared group where its emitting member is, with that member's reach. */
		template <class Member, class Light>
		void PlaceAtWinner(const Member& winner, Light& light)
		{
			light.position = GroupPosition(winner);
			light.radius = winner.light.radius;
			light.emitterRadius = winner.light.emitterRadius;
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
}
