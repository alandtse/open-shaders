#pragma once

#include "Utils/MathUtils.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace SnowDeformationMath
{
	constexpr float Pi = 3.14159265f;
	/** @brief Frame rate the per-step relaxation rates are tuned for. */
	constexpr float kReposeReferenceFps = 60.0f;

	/** @brief Ground footprint of a sphere or round print of a_radius. */
	inline float CircleFootprint(float a_radius)
	{
		return Pi * a_radius * a_radius;
	}

	/** @brief Ground footprint of a box whose half extents along the ground axes are a_halfX and a_halfY. */
	inline float BoxFootprint(float a_halfX, float a_halfY)
	{
		return 4.0f * std::max(a_halfX, 0.0f) * std::max(a_halfY, 0.0f);
	}

	/** @brief Ground footprint of a capsule of a_radius whose axis covers a_groundLength on the ground. */
	inline float CapsuleFootprint(float a_groundLength, float a_radius)
	{
		return 2.0f * a_radius * (std::max(a_groundLength, 0.0f) + 2.0f * a_radius);
	}

	/** @brief Clip a linearly interpolated clearance to the allowed terrain-contact band. */
	inline bool ClipContactInterval(float a_start, float a_end, float a_low, float a_high, float& a_first, float& a_last)
	{
		if (!std::isfinite(a_start) || !std::isfinite(a_end) || !std::isfinite(a_low) || !std::isfinite(a_high) || a_low > a_high)
			return false;
		const double delta = static_cast<double>(a_end) - a_start;
		if (delta == 0.0) {
			a_first = 0.0f;
			a_last = 1.0f;
			return a_start >= a_low && a_start <= a_high;
		}
		const double t0 = (static_cast<double>(a_low) - a_start) / delta;
		const double t1 = (static_cast<double>(a_high) - a_start) / delta;
		const double first = std::max(0.0, std::min(t0, t1));
		const double intervalEnd = std::min(1.0, std::max(t0, t1));
		if (first > intervalEnd)
			return false;
		a_first = static_cast<float>(first);
		a_last = static_cast<float>(intervalEnd);
		return true;
	}

	/** @brief Intersect an existing contact interval with the absolute shape-bottom reach limit. */
	inline bool ClipContactReach(float a_start, float a_end, float a_max, float& a_first, float& a_last)
	{
		if (!std::isfinite(a_start) || !std::isfinite(a_end) || !std::isfinite(a_max) || a_first > a_last)
			return false;
		if (a_start > a_max && a_end > a_max)
			return false;
		if (a_start > a_max || a_end > a_max) {
			const float crossing = static_cast<float>((static_cast<double>(a_max) - a_start) / (static_cast<double>(a_end) - a_start));
			if (a_start > a_max)
				a_first = std::max(a_first, crossing);
			else
				a_last = std::min(a_last, crossing);
		}
		return a_first <= a_last;
	}

	/** @brief Semi-major axis of an ellipse approximating the contacting capsule's planar projection. */
	inline float ContactHalfLength(float a_radius, float a_planarSpan)
	{
		return a_radius + 0.5f * std::max(a_planarSpan, 0.0f);
	}

	/** @brief Weight per footprint area for a body of a_weight resting on a_area; 0 when either is unknown. */
	inline float ContactPressure(float a_weight, float a_area)
	{
		return a_weight > 0.0f && a_area > 1e-3f ? a_weight / a_area : 0.0f;
	}

	/**
	 * @brief How much of a full print a body leaves, from 0 for something that settles on top of the snow to 1 for something that sinks fully.
	 * @details Smoothly interpolated on a log scale between a_light and a_heavy pressure. A pressure of 0 means the weight is unknown and leaves a full print.
	 */
	inline float WeightScale(float a_pressure, float a_light, float a_heavy)
	{
		if (!(a_pressure > 0.0f))
			return 1.0f;
		const float span = std::log(std::max(a_heavy, a_light * 1.001f) / std::max(a_light, 1e-9f));
		const float t = std::clamp(std::log(a_pressure / std::max(a_light, 1e-9f)) / span, 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	/** @brief Sample points along a capsule axis: one per capsule diameter of length, at least 1 and at most a_max. */
	inline size_t CapsuleSampleCount(float a_length, float a_radius, size_t a_max)
	{
		const float count = std::ceil(a_length / (2.0f * std::max(a_radius, 1e-3f)));
		return std::clamp(static_cast<size_t>(std::max(count, 1.0f)), size_t{ 1 }, std::max(a_max, size_t{ 1 }));
	}

	/** @brief Position of sample a_index of a_count along the axis, 0 at point A and 1 at point B; a single sample sits at the middle. */
	inline float CapsuleSampleParameter(size_t a_index, size_t a_count)
	{
		return a_count <= 1 ? 0.5f : static_cast<float>(a_index) / static_cast<float>(a_count - 1);
	}

	/** @brief Whether a capsule is a held item rather than a hand or finger: its axis is longer than a_handLength. */
	inline bool IsHeldItemCapsule(float a_length, float a_handLength)
	{
		return a_length > a_handLength;
	}

	/** @brief Radius of one round print covering a hand whose capsules span a_extentX by a_extentY on the ground, never below a_minRadius. */
	inline float BlobRadius(float a_extentX, float a_extentY, float a_minRadius)
	{
		return std::max(0.5f * std::max(a_extentX, a_extentY), a_minRadius);
	}

	/**
	 * @brief Whether a sphere of a_radius at a_centreZ reaches the snow over land at a_landZ.
	 * @param a_reach How far above the land the snow surface is, never below the ground contact tolerance.
	 * @param a_belowLimit How far under the land a sphere may sit before it counts as underground and is ignored.
	 */
	inline bool TouchesSnow(float a_centreZ, float a_radius, float a_landZ, float a_reach, float a_belowLimit)
	{
		const float clearance = a_centreZ - a_radius - a_landZ;
		return clearance <= a_reach && clearance >= -a_belowLimit;
	}

	/** @brief Whether a hand moved at least a_minMotion across the ground this frame, so it brushes the snow instead of resting in it. */
	inline bool IsBrushing(float a_moveX, float a_moveY, float a_minMotion)
	{
		return a_moveX * a_moveX + a_moveY * a_moveY >= a_minMotion * a_minMotion;
	}

	/** @brief Whether to use the root-print fallback only when collision shapes and contact candidates are both absent. */
	inline bool ShouldEmitRootFallbackPrint(bool a_hasCollisionShapes, bool a_hasContactCandidate) noexcept
	{
		return !a_hasCollisionShapes && !a_hasContactCandidate;
	}

	/** @brief Strength of an object's press, from 1 on the ground to 0 once its bottom is a_reach above it, so a falling item only dents the snow as it touches it. */
	inline float ObjectPressFactor(float a_clearance, float a_reach)
	{
		return std::clamp(1.0f - a_clearance / std::max(a_reach, 1e-3f), 0.0f, 1.0f);
	}

	/** @brief Print depth multiplier for an object landing at a_downSpeed: 1 at rest, rising to a_maxScale at a_refSpeed or faster. */
	inline float ImpactDepthScale(float a_downSpeed, float a_refSpeed, float a_maxScale)
	{
		return 1.0f + (std::max(a_maxScale, 1.0f) - 1.0f) * std::clamp(a_downSpeed / std::max(a_refSpeed, 1e-3f), 0.0f, 1.0f);
	}

	/** @brief Fraction of an object of a_height whose bottom at a_bottom sits under the snow surface at a_surface, from 0 (clear) to 1 (buried). */
	inline float SubmergedFraction(float a_bottom, float a_surface, float a_height)
	{
		return std::clamp((a_surface - a_bottom) / std::max(a_height, 1e-3f), 0.0f, 1.0f);
	}

	/** @brief Velocity multiplier over a_dt seconds for drag of a_strength per second at full burial, scaled by the buried fraction. */
	inline float DragFactor(float a_strength, float a_submerged, float a_dt)
	{
		return std::exp(-std::max(a_strength, 0.0f) * std::clamp(a_submerged, 0.0f, 1.0f) * std::max(a_dt, 0.0f));
	}

	/**
	 * @brief Height above the land where an object with a_weightScale (0 light, 1 heavy) comes to rest in a blanket of a_blanket
	 *        whose surface a_depression has been dug down: light objects float near the surface, heavy ones sink by their weight share of the blanket.
	 */
	inline float RestHeight(float a_blanket, float a_depression, float a_weightScale)
	{
		const float blanket = std::max(a_blanket, 0.0f);
		const float surface = blanket - std::clamp(a_depression, 0.0f, blanket);
		return std::max(surface - blanket * std::clamp(a_weightScale, 0.0f, 1.0f), 0.0f);
	}

	/** @brief Slope relaxation strength for an update of a_dt seconds, equal to a_rate at 60 fps and capped at 1, the stable limit of the four-neighbour relaxation. */
	inline float ReposeStep(float a_rate, float a_dt)
	{
		return std::clamp(a_rate * std::max(a_dt, 0.0f) * kReposeReferenceFps, 0.0f, 1.0f);
	}

	/**
	 * @brief Snowfall from 0 to 1 while the previous weather gives way to the current one as a_transition runs from 0 to 1.
	 * @details A transition that is not finite counts as complete.
	 */
	inline float BlendSnowfall(bool a_previousSnows, bool a_currentSnows, float a_transition)
	{
		return std::lerp(a_previousSnows ? 1.0f : 0.0f, a_currentSnows ? 1.0f : 0.0f, Util::ClampFinite(a_transition, 0.0f, 1.0f, 1.0f));
	}

	/**
	 * @brief Share of a print's depth left after one second: a_lifetime seconds fill it to a tenth, and snow falling at
	 *        a_snowfall (0 to 1) fills a further a_refill share per second at full strength.
	 */
	inline float KeepPerSecond(float a_lifetime, float a_refill, float a_snowfall)
	{
		return std::pow(0.1f, 1.0f / std::max(a_lifetime, 1e-3f)) * (1.0f - a_refill * std::clamp(a_snowfall, 0.0f, 1.0f));
	}

	/** @brief Retention of a soft-ground impression. Lifetime is relative to the snow setting. */
	inline float GroundKeep(float a_lifetime, float a_multiplier, float a_rainfall, bool a_sand, bool a_enabled, float a_deltaTime)
	{
		if (!a_enabled)
			return 0.0f;
		if (!(a_deltaTime > 0.0f))
			return 1.0f;
		const float lifetime = std::clamp(a_lifetime, 10.0f, 1800.0f) * std::clamp(a_multiplier, 0.1f, 5.0f);
		return std::pow(KeepPerSecond(lifetime, a_sand ? 0.05f : 0.0f, a_rainfall), a_deltaTime);
	}

	/** @brief Whether a probe read a_sampleFrame exists and is at most a_maxAge frames older than a_frame. */
	inline bool HasFreshBlanket(bool a_hasSample, uint64_t a_sampleFrame, uint64_t a_frame, uint64_t a_maxAge)
	{
		return a_hasSample && a_sampleFrame <= a_frame && a_frame - a_sampleFrame <= a_maxAge;
	}

	/** @brief Reuse an object probe only at a nearby support location and within its original gather-frame lifetime. */
	inline bool ObjectProbeMatches(uint64_t a_sampleFrame, uint64_t a_frame, uint64_t a_maxAge, double a_dx, double a_dy, float a_landDelta)
	{
		return HasFreshBlanket(true, a_sampleFrame, a_frame, a_maxAge) &&
		       std::hypot(a_dx, a_dy) <= 1.0 && std::abs(a_landDelta) <= 1.0f;
	}

	/** @brief Blanket height under an object from a probe read a_sampleFrame, 0 when there is no fresh read, never above a_cap. */
	inline float MeasuredBlanket(bool a_hasSample, uint64_t a_sampleFrame, uint64_t a_frame, uint64_t a_maxAge, float a_raise, float a_cap)
	{
		if (!HasFreshBlanket(a_hasSample, a_sampleFrame, a_frame, a_maxAge) || !(a_raise > 0.0f))
			return 0.0f;
		return std::min(a_raise, std::max(a_cap, 0.0f));
	}

	/** @brief Whether an object is probed for the snow under it: only while gathering, over snow that can be carved, and when drag or floating needs the reading. */
	inline bool ProbesSnow(bool a_gathering, float a_carve, bool a_snowDrag, bool a_floatCandidate)
	{
		return a_gathering && a_carve > 0.0f && (a_snowDrag || a_floatCandidate);
	}

	/** @brief External snow depression under a max-combined field: ignore readings explained by the item's own dent, and return the full reading when a deeper external print exceeds it. */
	inline float ExternalDepression(float a_depression, float a_ownDent, float a_tolerance = 0.05f)
	{
		if (a_depression <= 0.0f)
			return 0.0f;
		if (a_ownDent > 0.0f && a_depression <= a_ownDent + std::max(a_tolerance, 0.0f))
			return 0.0f;
		return a_depression;
	}

	/** @brief Whether an object contact carves the snow: not while a fresh probe read shows no snow under a float candidate, nor when too light. */
	inline bool PressesSnow(bool a_noSnow, float a_weightScale, float a_minWeightScale)
	{
		return !a_noSnow && a_weightScale >= a_minWeightScale;
	}

	/** @brief Cap a floating stamp's depth so even peak positive churn noise stays within a_sinkCap. */
	inline float FloatingStampDepth(float a_stampDepth, float a_sinkCap, float a_churn)
	{
		const float cap = std::max(a_sinkCap, 0.0f) / (1.0f + std::max(a_churn, 0.0f));
		return std::min(std::max(a_stampDepth, 0.0f), cap);
	}

	/** @brief Worst-case centre depression produced by an object's own stamp, including churn noise and blanket carve. */
	inline float OwnStampDent(float a_stampDepth, float a_churn, float a_carve)
	{
		return std::max(a_stampDepth, 0.0f) * (1.0f + std::max(a_churn, 0.0f)) + std::max(a_carve, 0.0f);
	}

	/** @brief Whether snow physics still runs for an object: over snow, or while it floats and must be released. */
	inline bool RunsSnowPhysics(float a_blanket, bool a_floated)
	{
		return a_blanket > 0.0f || a_floated;
	}

	/** @brief Whether a floated object hangs more than a_margin above its rest height and must come down. */
	inline bool ReleasesFloat(bool a_floated, float a_bottom, float a_rest, float a_margin)
	{
		return a_floated && a_bottom - a_rest > a_margin;
	}

	/** @brief Upward speed that lifts an object whose bottom is a_depth under its floor, growing by a_spring per second and capped at a_maxRise. */
	inline float FloorRiseSpeed(float a_depth, float a_spring, float a_maxRise)
	{
		return std::clamp(a_depth * a_spring, 0.0f, a_maxRise);
	}

	/** @brief Fraction of walking speed lost wading a_buried deep with legs a_legHeight long, reaching a_strength at full burial. */
	inline float WadeSlowdown(float a_buried, float a_legHeight, float a_strength)
	{
		return std::clamp(a_strength, 0.0f, 1.0f) * std::clamp(a_buried / std::max(a_legHeight, 1e-3f), 0.0f, 1.0f);
	}

	/** @brief Whether a race name has a word starting with frost, ice, icy, snow or ghost, so the creature is at home in the cold. */
	inline bool IsColdAdaptedName(std::string_view a_name)
	{
		constexpr std::string_view prefixes[] = { "frost", "ice", "icy", "snow", "ghost" };
		size_t start = 0;
		while (start < a_name.size()) {
			while (start < a_name.size() && !std::isalpha(static_cast<unsigned char>(a_name[start])))
				++start;
			size_t end = start;
			while (end < a_name.size() && std::isalpha(static_cast<unsigned char>(a_name[end])))
				++end;
			const std::string_view word = a_name.substr(start, end - start);
			for (const auto prefix : prefixes) {
				if (word.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), word.begin(), [](char a_prefix, char a_char) { return a_prefix == std::tolower(static_cast<unsigned char>(a_char)); }))
					return true;
			}
			start = end;
		}
		return false;
	}
}
