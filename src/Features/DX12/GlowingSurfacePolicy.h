#pragma once

#include "../LightLimitFix/RadiusMath.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <span>
#include <vector>

namespace DX12Native
{
	/** @brief One small piece of a glowing surface in world space. */
	struct GlowSample
	{
		float3 position, normal, radiance;
		float area = 0;
	};

	/** @brief A glowing surface patch that lights the room as one lamp. */
	struct GlowEmitter
	{
		float3 position{};
		/** @brief Radius of the disc that looks as large as the patch. */
		float radius = 0;
		/** @brief Side a flat patch faces. Zero for a body that glows all round. */
		float3 normal{};
		/** @brief Distance from the centre that the patch itself covers. */
		float extent = 0;
		/** @brief Radiant intensity divided by pi, like engine lamp colors. */
		float3 intensity{};
		/** @brief Belongs to an object that can move, whose mesh is traced apart from the room. */
		bool moving = false;
	};

	/** @brief Transforms a point by a row-major 3x4 matrix. */
	inline float3 ToWorld(const std::array<float, 12>& m, const float3& p)
	{
		return { m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3], m[4] * p.x + m[5] * p.y + m[6] * p.z + m[7],
			m[8] * p.x + m[9] * p.y + m[10] * p.z + m[11] };
	}

	/** @brief Brightest channel below which a surface is too dim to light a room. */
	inline constexpr float kMinGlowRadiance = 0.05f;
	/** @brief Glowing patches that may act as lamps at once. */
	inline constexpr size_t kMaxGlowLamps = 64;

	inline float PeakChannel(const float3& color) { return std::max({ color.x, color.y, color.z }); }

	/** @brief Splits samples into patches small enough to act as single lamps and appends one emitter for each. */
	inline void AppendGlowEmitters(std::span<GlowSample> samples, std::vector<GlowEmitter>& output, uint32_t splits = 3)
	{
		constexpr float kPatchExtent = 160.0f, kFlat = 0.8f, kSurfaceOffset = 3.0f;
		// A closed body shows a quarter of its area on average. A flat one shows all of it to one side.
		constexpr float kBodyVisible = 0.25f, kBodyShare = 0.25f, kFlatShare = 0.5f;
		if (samples.empty())
			return;
		auto low = samples.front().position, high = low;
		float3 power{}, centre{}, facing{};
		float area = 0, total = 0;
		for (const auto& sample : samples) {
			low = float3::Min(low, sample.position);
			high = float3::Max(high, sample.position);
			const float weight = PeakChannel(sample.radiance) * sample.area;
			power += sample.radiance * sample.area;
			centre += sample.position * weight;
			facing += sample.normal * weight;
			area += sample.area;
			total += weight;
		}
		const auto size = high - low;
		const float longest = PeakChannel(size);
		if (splits && longest > kPatchExtent) {
			const auto axis = longest == size.x ? &float3::x : longest == size.y ? &float3::y :
			                                                                       &float3::z;
			const float middle = (low.*axis + high.*axis) * 0.5f;
			const auto second = std::ranges::partition(samples, [&](const GlowSample& sample) { return sample.position.*axis < middle; });
			const auto first = samples.first(samples.size() - second.size());
			if (!first.empty() && second.size()) {
				AppendGlowEmitters(first, output, splits - 1);
				AppendGlowEmitters(samples.last(second.size()), output, splits - 1);
				return;
			}
		}
		if (!(total > 0) || !std::isfinite(total))
			return;
		centre /= total;
		facing /= total;
		const float coherence = std::min(facing.Length(), 1.0f);
		GlowEmitter emitter;
		if (coherence > kFlat)
			emitter.normal = facing / coherence;
		emitter.position = centre + emitter.normal * kSurfaceOffset;
		emitter.extent = longest * 0.5f;
		emitter.radius = std::min(std::sqrt(area * std::lerp(kBodyVisible, 1.0f, coherence) * std::numbers::inv_pi_v<float>), kPatchExtent * 0.5f);
		emitter.intensity = power * (std::lerp(kBodyShare, kFlatShare, coherence) * std::numbers::inv_pi_v<float>);
		output.push_back(emitter);
	}

	/** @brief Places a patch found in model space with the current transform of its object. */
	inline GlowEmitter PlaceGlowEmitter(GlowEmitter emitter, const std::array<float, 12>& transform)
	{
		const auto origin = ToWorld(transform, {});
		const float scale = (ToWorld(transform, { 1, 0, 0 }) - origin).Length();
		if (emitter.normal != float3{} && scale > 0)
			emitter.normal = (ToWorld(transform, emitter.normal) - origin) / scale;
		emitter.position = ToWorld(transform, emitter.position);
		emitter.radius *= scale;
		emitter.extent *= scale;
		emitter.intensity *= scale * scale;
		emitter.moving = true;
		return emitter;
	}

	/** @brief Hue of the patch in the gamma-encoded form used by lamp colors. */
	inline float3 GlowLampColor(const GlowEmitter& emitter)
	{
		constexpr float kAuthoredColorGamma = 2.2f;
		const float peak = PeakChannel(emitter.intensity);
		const auto encode = [&](float value) { return std::pow(std::max(value, 0.0f) / peak, 1.0f / kAuthoredColorGamma); };
		return { encode(emitter.intensity.x), encode(emitter.intensity.y), encode(emitter.intensity.z) };
	}

	/** @brief Fade that makes an inverse-square lamp shine as strongly as the patch. */
	inline float GlowFade(const GlowEmitter& emitter, float strength)
	{
		return PeakChannel(emitter.intensity) * strength / ISLMath::ScaledUnitsSq;
	}

	/** @brief Distance at which a glowing patch has faded out. */
	inline float GlowReach(float fade)
	{
		constexpr float kFarthest = 2048.0f;
		return std::min(std::sqrt(ISLMath::ScaledUnitsSq * std::max(fade, 0.0f) / ISLMath::DefaultShadowCasterCutoff), kFarthest);
	}

	/** @brief Reports a placed lamp in or beside a glowing patch, such as the light of a fire. */
	inline bool LampReplacesGlow(const GlowEmitter& emitter, const float3& lamp)
	{
		constexpr float kNearby = 64.0f, kLargestBody = 64.0f;
		const float reach = kNearby + std::min(emitter.extent, kLargestBody);
		return float3::DistanceSquared(emitter.position, lamp) < reach * reach;
	}

	/** @brief Picks the strongest patches at a position, preserving input order. */
	inline std::vector<uint32_t> SelectGlowEmitters(std::span<const GlowEmitter> emitters, std::span<const float3> lamps,
		const float3& viewer, float strength, size_t limit = kMaxGlowLamps)
	{
		constexpr float kShortestReach = 48.0f, kNearViewer = 256.0f;
		std::vector<std::pair<float, uint32_t>> candidates;
		for (uint32_t i = 0; i < emitters.size(); ++i) {
			const float fade = GlowFade(emitters[i], strength);
			if (GlowReach(fade) < kShortestReach || std::ranges::any_of(lamps, [&](const auto& lamp) { return LampReplacesGlow(emitters[i], lamp); }))
				continue;
			candidates.emplace_back(fade / std::max(float3::DistanceSquared(emitters[i].position, viewer), kNearViewer * kNearViewer), i);
		}
		if (candidates.size() > limit) {
			std::ranges::nth_element(candidates, candidates.begin() + limit, std::greater{});
			candidates.resize(limit);
		}
		std::vector<uint32_t> result;
		result.reserve(candidates.size());
		for (const auto& [score, index] : candidates)
			result.push_back(index);
		std::ranges::sort(result);
		return result;
	}
}
