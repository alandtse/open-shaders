#pragma once

#include "../../../package/Shaders/Common/IlluminationBins.hlsli"
#include "../../../package/Shaders/Common/IlluminationHit.hlsli"
#include "IlluminationAtlas.h"
#include "NativeResourceUpload.h"
#include "NativeWorldClusterPolicy.h"

#include <algorithm>
#include <array>
#include <bit>
#include <span>
#include <vector>

namespace DX12Native
{
	/** @brief Conservative world-space lamp indices while the full cluster grid is unavailable. */
	struct IlluminationBins
	{
		static_assert(kClusterLightLimit <= kBinWordBits * kBinWordBits);
		static constexpr uint32_t kCells = kBinSide * kBinSide * kBinSide;
		winrt::com_ptr<ID3D12Resource> buffer;
		std::vector<WorldClusters::Sphere> envelopes;
		std::vector<uint32_t> words;

		D3D12_GPU_VIRTUAL_ADDRESS Address() const { return buffer->GetGPUVirtualAddress(); }

		/** @brief Publish both a replacement bitmask and a compact list for moved or new lamps. */
		void Patch(ID3D12Device* device, std::span<const uint32_t> indices)
		{
			envelopes.clear();
			words.assign(kPatchOffset + indices.size(), 0);
			words.front() = uint32_t(indices.size());
			for (size_t i = 0; i < indices.size(); ++i) {
				const auto index = indices[i];
				words[1 + index / kBinWordBits] |= 1u << (index % kBinWordBits);
				words[kPatchOffset + i] = index;
			}
			const auto bytes = words.size() * sizeof(uint32_t);
			auto* data = HitUpload::Reserve(buffer, device, bytes, L"RaytracedIllumination::LampPatch");
			Util::WriteNativeUpload(data, words.data(), bytes);
		}

		/** @brief Keep the same conservative world bins on the raster and raytracing paths. */
		template <class SphereAt>
		bool Build(size_t count, SphereAt sphere)
		{
			if (!words.empty() && envelopes.size() == count) {
				size_t i = 0;
				for (; i < count; ++i) {
					const auto observed = sphere(i);
					if (WorldClusters::Valid(observed) && !WorldClusters::Contains(envelopes[i], observed))
						break;
				}
				if (i == count)
					return false;
			}
			envelopes.resize(count);
			std::array<float, 3> lower{}, upper{};
			bool first = true;
			for (size_t i = 0; i < count; ++i) {
				const auto observed = sphere(i);
				envelopes[i] = {};
				if (!WorldClusters::Valid(observed))
					continue;
				auto& bounds = envelopes[i];
				bounds = WorldClusters::Envelope(observed);
				for (size_t axis = 0; axis < lower.size(); ++axis) {
					const float lo = bounds.center[axis] - bounds.radius;
					const float hi = bounds.center[axis] + bounds.radius;
					lower[axis] = first ? lo : std::min(lower[axis], lo);
					upper[axis] = first ? hi : std::max(upper[axis], hi);
				}
				first = false;
			}
			words.assign(kBinHeader + kCells * kBinStride, 0);
			std::array<float, 3> inverse{};
			for (size_t axis = 0; axis < lower.size(); ++axis) {
				inverse[axis] = kBinSide / std::max(WorldClusters::kMinCellExtent, upper[axis] - lower[axis]);
				words[axis] = std::bit_cast<uint32_t>(lower[axis]);
				words[kBinHeader / 2 + axis] = std::bit_cast<uint32_t>(inverse[axis]);
			}
			for (uint32_t i = 0; i < envelopes.size() && i < kClusterLightLimit; ++i) {
				const auto& bound = envelopes[i];
				if (!WorldClusters::Valid(bound))
					continue;
				std::array<uint32_t, 3> lo{}, hi{};
				for (size_t axis = 0; axis < lower.size(); ++axis) {
					const auto index = [&](float p) {
						return uint32_t(std::clamp((p - lower[axis]) * inverse[axis], 0.f, float(kBinSide - 1)));
					};
					lo[axis] = index(bound.center[axis] - bound.radius);
					hi[axis] = index(bound.center[axis] + bound.radius);
				}
				const auto word = i / kBinWordBits;
				for (auto z = lo[2]; z <= hi[2]; ++z)
					for (auto y = lo[1]; y <= hi[1]; ++y)
						for (auto x = lo[0]; x <= hi[0]; ++x) {
							const auto cell = kBinHeader + (x + kBinSide * (y + kBinSide * z)) * kBinStride;
							++words[cell];
							words[cell + 1] |= 1u << word;
							words[cell + 2 + word] |= 1u << (i % kBinWordBits);
						}
			}
			return true;
		}

		/** @brief Keep the original inventory indices including any empty slots for rejected lights. */
		void Update(ID3D12Device* device, std::span<const HitLight> lights)
		{
			const auto sphere = [&](size_t i) {
				const auto& p = lights[i].positionRadius;
				return WorldClusters::Sphere{ { p.x, p.y, p.z }, p.w };
			};
			if (!Build(lights.size(), sphere) && buffer)
				return;
			const auto bytes = words.size() * sizeof(uint32_t);
			auto* data = HitUpload::Reserve(buffer, device, bytes, L"RaytracedIllumination::LampBins");
			Util::WriteNativeUpload(data, words.data(), bytes);
		}
	};
}
