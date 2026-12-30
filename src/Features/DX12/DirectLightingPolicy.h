#pragma once

#include "../../../package/Shaders/Common/DirectLightingABI.hlsli"
#include "../../../package/Shaders/Common/IlluminationHit.hlsli"
#include "../../../package/Shaders/Common/NativeClusterLayout.hlsli"
#include "IlluminationSettings.h"

#include <DirectXMath.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <numbers>
#include <optional>

namespace DX12Native
{
	/** @brief World-space camera rays as a plane that is linear in pixel coordinates. */
	struct ViewRays
	{
		float4 corner, column, row, eye;
	};

	/** @brief Builds pixel rays from column-vector inverse matrices. The eye is relative to the camera adjustment. */
	inline ViewRays BuildViewRays(const DirectX::XMFLOAT4X4& inverseProjection, const DirectX::XMFLOAT4X4& inverseView, uint32_t width, uint32_t height)
	{
		constexpr float kInteriorDepth = 0.5f;
		const auto direction = [&](float x, float y) {
			const std::array<float, 4> clip{ x, y, kInteriorDepth, 1.0f };
			std::array<float, 4> view{};
			for (int row = 0; row < 4; ++row)
				for (int column = 0; column < 4; ++column)
					view[row] += inverseProjection.m[row][column] * clip[column];
			for (int axis = 0; axis < 3; ++axis)
				view[axis] /= view[3];
			const float forward = std::abs(view[2]);
			std::array<float, 3> world{};
			for (int row = 0; row < 3; ++row)
				for (int column = 0; column < 3; ++column)
					world[row] += inverseView.m[row][column] * view[column] / forward;
			return world;
		};
		const auto corner = direction(-1, 1), right = direction(1, 1), bottom = direction(-1, -1);
		ViewRays rays;
		rays.corner = { corner[0], corner[1], corner[2], 0 };
		rays.column = { (right[0] - corner[0]) / width, (right[1] - corner[1]) / width, (right[2] - corner[2]) / width, 0 };
		rays.row = { (bottom[0] - corner[0]) / height, (bottom[1] - corner[1]) / height, (bottom[2] - corner[2]) / height, 0 };
		rays.eye = { inverseView.m[0][3], inverseView.m[1][3], inverseView.m[2][3], 0 };
		return rays;
	}

	/** @brief Lets a column-vector matrix take positions measured from another origin. The offset leads from its own origin to the new one. */
	inline DirectX::XMFLOAT4X4 TranslateInput(DirectX::XMFLOAT4X4 matrix, const std::array<float, 3>& offset)
	{
		for (auto& row : matrix.m)
			row[3] += row[0] * offset[0] + row[1] * offset[1] + row[2] * offset[2];
		return matrix;
	}

	/** @brief First cell of the camera-centred visibility volume. */
	inline std::array<int32_t, 4> DirectVolumeOrigin(const float4& eye, uint32_t cascade)
	{
		const float cell = DirectVolumeCell(cascade);
		const auto axis = [&](float value) { return int32_t(std::floor(value / cell)) - int32_t(kDirectVolumeSide / 2); };
		return { axis(eye.x), axis(eye.y), axis(eye.z), 0 };
	}

	/** @brief Physical radius of a lamp whose record defines none, optionally scaled by its reach. */
	inline float LampRadius(float reach, const DX12::DirectLightingSettings& settings)
	{
		constexpr float kReferenceReach = 512.0f, kSmallest = 0.35f, kLargest = 2.0f;
		return settings.lampSize * (settings.sizeByReach ? std::clamp(reach / kReferenceReach, kSmallest, kLargest) : 1.0f);
	}

	/** @brief Reports whether an object is a light fixture, whose own mesh must not block a lamp inside it. */
	constexpr bool IsLampFixture(float extent, bool glows)
	{
		constexpr float kSmallObject = 48.0f, kLargestFixture = 256.0f;
		return extent <= (glows ? kLargestFixture : kSmallObject);
	}

	/** @brief What tracing needs to know about a lamp beyond its light. */
	struct LampSource
	{
		float emitterRadius = 0;
		uint32_t reference = 0;  // Form ID of the lamp or of the object that carries it.
		bool authoredShadowCaster = false, carried = false, traceable = true;
	};

	/**
	 * @brief Adds the emitter radius and shadow clearance to a packed lamp.
	 * The radius uses the attenuation channel its falloff leaves free: the fourth for inverse-square lamps, else the second.
	 */
	inline HitLight PackDirectLight(HitLight light, const LampSource& source, const DX12::DirectLightingSettings& settings)
	{
		constexpr float kPanelClearance = 1.0f;
		if (light.positionRadius.w <= 0)
			return light;
		const bool glowing = light.spot.w == kDirectGlowCone;
		const bool panel = glowing && (light.spot.x != 0 || light.spot.y != 0 || light.spot.z != 0);
		const float clearance = glowing ? (panel ? kPanelClearance : source.emitterRadius + kDirectGlowClearance) : settings.fixtureClearance;
		const bool casts = settings.shadows && (source.authoredShadowCaster || settings.allLampsCastShadows);
		light.colorClearance.w = !source.traceable ? kDirectUntraceable :
		                         casts             ? clearance + (source.carried ? kDirectCarriedLamp : 0.0f) :
		                                             kDirectNoShadow;
		(light.attenuation.z > 0 ? light.attenuation.w : light.attenuation.y) =
			settings.stochastic ? (glowing ? source.emitterRadius : LampRadius(light.positionRadius.w, settings)) : 0.0f;
		light.reference = glowing ? kHitAnyFixture : source.reference;
		return light;
	}

	/** @brief Lamps handed to tracing. A shorter list while clusters rebuild would drop or black out shadows for a frame. */
	constexpr size_t TracedLampCount(size_t sources, size_t raster)
	{
		return std::min({ sources, raster, size_t(kClusterLightLimit) });
	}

	/** @brief Tangent of the sun's angular radius. */
	inline float SunSpread(float angularDiameterDegrees)
	{
		return std::tan(angularDiameterDegrees * std::numbers::pi_v<float> / 360.0f);
	}

	/** @brief Decides when traced visibility stands in for the engine's shadow maps and counts what was skipped. */
	class ShadowMapReplacement
	{
	public:
		/** @brief Frames the last result may be reused before the engine's shadow maps return. */
		static constexpr uint32_t kGraceFrames = 1;

		/** @brief Records a frame whose traced visibility reached the raster consumers. */
		void Deliver(uint32_t frame)
		{
			delivered.store(frame, std::memory_order_relaxed);
			allowGrace.store(true, std::memory_order_relaxed);
			valid.store(true, std::memory_order_release);
		}
		/** @brief Keep the current volume for already skipped draws, then resume shadow maps. */
		void Expire(uint32_t frame)
		{
			if (frame == delivered.load(std::memory_order_acquire))
				allowGrace.store(false, std::memory_order_release);
		}
		/** @brief Restores the engine's shadow maps until the next delivery. */
		void Stop() { valid.store(false, std::memory_order_release); }
		/** @brief Reports whether shadow maps are unused in this frame. */
		bool Active(uint32_t frame) const
		{
			return valid.load(std::memory_order_acquire) && frame - delivered.load(std::memory_order_relaxed) <=
				(allowGrace.load(std::memory_order_acquire) ? kGraceFrames : 0u);
		}
		/** @brief Counts one shadow-map draw and returns whether to skip it. */
		bool Skip(uint32_t frame)
		{
			const bool skip = Active(frame);
			(skip ? skipped : drawn).fetch_add(1, std::memory_order_relaxed);
			if (!skip)
				lastDrawn.store(frame, std::memory_order_relaxed);
			return skip;
		}
		uint64_t Skipped() const { return skipped.load(std::memory_order_relaxed); }
		uint64_t Drawn() const { return drawn.load(std::memory_order_relaxed); }
		uint32_t LastDrawnFrame() const { return lastDrawn.load(std::memory_order_relaxed); }

	private:
		std::atomic<bool> valid{ false }, allowGrace{ false };
		std::atomic<uint32_t> delivered{ 0 }, lastDrawn{ 0 };
		std::atomic<uint64_t> skipped{ 0 }, drawn{ 0 };
	};
}
