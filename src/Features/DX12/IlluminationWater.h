#pragma once

#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"
#include "Buffer.h"
#include "Globals.h"
#include "Utils/GameConstants.h"
#include "Utils/MathUtils.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

namespace DX12Native
{
	/** @brief Local water meshes can sit above the exterior cell's water level. */
	class IlluminationWater
	{
		struct Area
		{
			float4 bounds;
			float4 plane;
			bool operator==(const Area&) const = default;
		};

		struct Snapshot
		{
			uint32_t count = 0, enabled = 0;
			float lower = 0, upper = 0;
			std::array<Area, kIlluminationWaterAreas> areas{};
			bool operator==(const Snapshot&) const = default;
		};
		static_assert(sizeof(Snapshot) == 16 + kIlluminationWaterAreas * 32);

		static Snapshot Capture(const float4& camera)
		{
			auto* system = RE::TESWaterSystem::GetSingleton();
			if (!system || !Util::AreFinite(camera.x, camera.y))
				return {};
			const auto* world = globals::game::tes ? globals::game::tes->GetRuntimeData2().worldSpace : nullptr;

			constexpr size_t kCandidateLimit = 128;
			constexpr float kRadius = Util::ExteriorCellSize;
			constexpr float kFlatNormal = 0.999f;
			constexpr float kMaxThickness = 10.0f;
			std::array<Area, kCandidateLimit> candidates;
			size_t count = 0;
			const auto distanceSquared = [&](const Area& area) {
				const auto& b = area.bounds;
				const float dx = std::max(0.f, std::abs(camera.x - b.x) - b.z);
				const float dy = std::max(0.f, std::abs(camera.y - b.y) - std::abs(b.w));
				return dx * dx + dy * dy;
			};
			{
				const RE::BSSpinLockGuard guard(system->lock);
				if (!system->enabled || (world && system->worldSpace && system->worldSpace != world))
					return {};
				for (const auto& object : system->waterObjects) {
					if (count == candidates.size())
						break;
					if (!object || (object->shape && object->shape.get() == system->defaultDisplacementWaterObject.get()))
						continue;
					const auto& plane = object->plane;
					const auto& n = plane.normal;
					if (!Util::IsFinite(n) || !std::isfinite(plane.constant) || std::abs(n.z) < kFlatNormal)
						continue;
					const auto append = [&](const RE::NiPoint3& center, float width, float height) {
						if (!Util::AreFinite(center.x, center.y, width, height) || width <= 0 || height == 0)
							return;
						Area area{ { center.x, center.y, width, height }, { n.x, n.y, n.z, plane.constant } };
						if (distanceSquared(area) <= kRadius * kRadius)
							candidates[count++] = area;
					};
					if (object->multiBounds.empty() && object->shape) {
						const auto& sphere = object->shape->worldBound;
						if (sphere.radius <= kRadius)
							append(sphere.center, sphere.radius, -sphere.radius);
					}
					for (const auto& box : object->multiBounds) {
						if (count == candidates.size())
							break;
						if (box && std::abs(box->size.z) <= kMaxThickness)
							append(box->center, std::abs(box->size.x), std::abs(box->size.y));
					}
				}
			}
			Snapshot result;
			result.count = uint32_t(std::min(count, result.areas.size()));
			std::partial_sort(candidates.begin(), candidates.begin() + result.count, candidates.begin() + count,
				[&](const Area& a, const Area& b) { return distanceSquared(a) < distanceSquared(b); });
			for (uint32_t i = 0; i < result.count; ++i) {
				const auto& area = candidates[i];
				result.areas[i] = area;
				const auto& b = area.bounds;
				const auto& p = area.plane;
				const float center = (p.w - p.x * b.x - p.y * b.y) / p.z;
				const float span = (std::abs(p.x * b.z) + std::abs(p.y * b.w)) / std::abs(p.z);
				result.lower = i ? std::min(result.lower, center - span) : center - span;
				result.upper = i ? std::max(result.upper, center + span) : center + span;
			}
			return result;
		}

		std::unique_ptr<ConstantBuffer> constants;
		Snapshot cached;
		uint32_t lastScope = 0, lastFrame = 0;
		float4 lastOrigin{};

	public:
		/** @brief Bound local water planes in screen tiles using the same view as the primary hit.
		 * Near-plane crossings conservatively cover the viewport. */
		void Bin(const globals::FrameBuffer& view, std::array<uint32_t, kWaterTileCount>& tiles) const
		{
			if (!cached.enabled)
				return;
			const auto& adjust = view.CameraPosAdjust;
			const auto& m = view.CameraViewProj.m;
			constexpr float kNear = 0.001f, kPad = 0.001f;
			for (uint32_t i = 0; i < cached.count; ++i) {
				const auto& area = cached.areas[i];
				const auto& b = area.bounds;
				const auto& p = area.plane;
				float left = 1.f, right = 0.f, top = 1.f, bottom = 0.f;
				for (uint32_t corner = 0; corner < 4; ++corner) {
					const float x = b.x + (corner & 1 ? b.z : -b.z);
					const float y = b.y + (corner & 2 ? b.w : -b.w);
					const float z = (p.w - p.x * x - p.y * y) / p.z;
					const auto project = [&](size_t row) {
						return m[row][0] * (x - adjust.x) + m[row][1] * (y - adjust.y) +
						       m[row][2] * (z - adjust.z) + m[row][3];
					};
					const float w = project(3);
					if (!(w > kNear)) {
						left = top = 0;
						right = bottom = 1;
						break;
					}
					const float u = 0.5f + 0.5f * project(0) / w;
					const float v = 0.5f - 0.5f * project(1) / w;
					left = std::min(left, u - kPad);
					right = std::max(right, u + kPad);
					top = std::min(top, v - kPad);
					bottom = std::max(bottom, v + kPad);
				}
				const auto tile = [](float uv) {
					return std::min(uint32_t(std::clamp(uv, 0.f, 1.f) * kWaterTileAxis), kWaterTileAxis - 1);
				};
				for (uint32_t row = tile(top); row <= tile(bottom); ++row)
					for (uint32_t column = tile(left); column <= tile(right); ++column)
						tiles[row * kWaterTileAxis + column] |= 1u << i;
			}
		}

		/** @brief Refresh streamed world-space footprints without retaining any scene objects. */
		ID3D11Buffer* Get(uint32_t scope, uint32_t frame, bool reset, bool enabled, const float4& origin)
		{
			constexpr uint32_t kRefreshFrames = 16, kDryRefreshFrames = 64;
			constexpr float kRelocate = Util::ExteriorCellSize / 8.0f;
			const auto dx = origin.x - lastOrigin.x, dy = origin.y - lastOrigin.y;
			const bool moved = dx * dx + dy * dy >= kRelocate * kRelocate;
			const auto interval = cached.count ? kRefreshFrames : kDryRefreshFrames;
			if (!constants || cached.enabled != uint32_t(enabled) ||
				(enabled && (lastScope != scope || reset || moved || frame - lastFrame >= interval))) {
				ZoneScopedN("DX12.Illumination.GatherWater");
				auto snapshot = enabled ? Capture(origin) : Snapshot{};
				TracyPlot("DX12.Illumination.WaterAreas", int64_t(snapshot.count));
				lastOrigin = origin;
				snapshot.enabled = uint32_t(enabled);
				if (!constants || snapshot != cached) {
					if (!constants)
						constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Snapshot>(), "RaytracedIllumination::WaterAreas");
					constants->Update(snapshot);
					cached = snapshot;
				}
				lastScope = scope;
				lastFrame = frame;
			}
			return constants->CB();
		}
	};
}
