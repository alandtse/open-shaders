#include "WindFieldReadback.h"
#include "Utils/MathUtils.h"

#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace ScreenSpacePhysicalParticles
{
	std::array<float, 4> WindFieldSnapshot::Sample(std::array<float, 3> a_position) const noexcept
	{
		std::array<float, 4> result{};
		for (float coordinate : a_position)
			if (!std::isfinite(coordinate))
				return result;
		float remaining = 1.0F;
		for (const auto& grid : cascades) {
			if (!(grid.cellSize > 0) || grid.width == 0 || grid.height == 0 || grid.cells.empty())
				continue;
			const std::array<unsigned, 3> dimensions{ grid.width, grid.width, grid.height };
			std::array<float, 3> fraction{};
			std::array<int, 3> base{};
			float weight = 1.0F;
			for (unsigned axis = 0; axis < 3; ++axis) {
				const float cells = (a_position[axis] - grid.origin[axis]) / grid.cellSize;
				const float border = std::min(cells, float(dimensions[axis]) - cells);
				const float inset = dimensions[axis] >= 5 ? 0.5F : 0.0F;
				weight = std::min(weight, std::clamp((border - inset) / std::min(2.0F, dimensions[axis] * 0.5F), 0.0F, 1.0F));
				const float texel = std::clamp(cells - 0.5F, 0.0F, float(dimensions[axis] - 1));
				base[axis] = static_cast<int>(texel);
				fraction[axis] = texel - base[axis];
			}
			if (weight <= 0)
				continue;
			std::array<float, 4> filtered{};
			for (unsigned corner = 0; corner < 8; ++corner) {
				std::array<unsigned, 3> index{};
				float blend = 1.0F;
				for (unsigned axis = 0; axis < 3; ++axis) {
					const unsigned high = (corner >> axis) & 1U;
					index[axis] = std::min(unsigned(base[axis]) + high, dimensions[axis] - 1);
					blend *= high ? fraction[axis] : 1.0F - fraction[axis];
				}
				const auto& value = grid.cells[(index[2] * grid.width + index[1]) * grid.width + index[0]];
				for (unsigned channel = 0; channel < 4; ++channel)
					filtered[channel] += value[channel] * blend;
			}
			const float fluid = 1.0F - std::clamp(filtered[3], 0.0F, 1.0F);
			if (fluid > Util::kFluidWeightEpsilon)
				for (unsigned axis = 0; axis < 3; ++axis)
					result[axis] += filtered[axis] * (remaining * weight / fluid);
			remaining *= 1.0F - weight;
			if (remaining <= 0)
				break;
		}
		result[3] = 1.0F - remaining;
		return result;
	}

	bool WindFieldReadback::Queue(ID3D11Device* a_device, ID3D11DeviceContext* a_context,
		const std::array<ID3D11ShaderResourceView*, kWindCascadeCount>& a_views, const WindFieldSnapshot& a_mapping, std::uint64_t a_revision)
	{
		if (a_revision == lastQueued)
			return false;
		std::array<Microsoft::WRL::ComPtr<ID3D11Resource>, kWindCascadeCount> sources;
		std::array<D3D11_TEXTURE3D_DESC, kWindCascadeCount> descs{};
		for (unsigned i = 0; i < kWindCascadeCount; ++i) {
			if (!a_views[i])
				return false;
			a_views[i]->GetResource(sources[i].GetAddressOf());
			Microsoft::WRL::ComPtr<ID3D11Texture3D> texture;
			if (FAILED(sources[i].As(&texture)))
				return false;
			texture->GetDesc(&descs[i]);
			if (descs[i].Format != DXGI_FORMAT_R32G32B32A32_FLOAT || descs[i].Width != descs[i].Height || descs[i].MipLevels != 1)
				return false;
		}
		for (unsigned i = 0; i < kWindCascadeCount; ++i) {
			auto& staging = stagingDescs[i];
			if (descs[i].Width == staging.Width && descs[i].Depth == staging.Depth)
				continue;
			staging = descs[i];
			staging.Usage = D3D11_USAGE_STAGING;
			staging.BindFlags = staging.MiscFlags = 0;
			staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			const auto name = std::format("SSPP::WindReadback Cascade {} Slot %zu", i);
			try {
				ring.Create(a_device, staging, name.c_str(), i);
			} catch (const winrt::hresult_error&) {
				staging = {};
				return false;
			}
		}
		auto* slot = ring.Acquire();
		if (!slot)
			return false;
		for (unsigned i = 0; i < kWindCascadeCount; ++i) {
			a_context->CopyResource(slot->resources[i].get(), sources[i].Get());
			auto& cascade = slot->meta.cascades[i];
			cascade.origin = a_mapping.cascades[i].origin;
			cascade.cellSize = a_mapping.cascades[i].cellSize;
			cascade.width = descs[i].Width;
			cascade.height = descs[i].Depth;
		}
		slot->meta.frame = a_mapping.frame;
		slot->meta.epoch = a_mapping.epoch;
		ring.Submit(*slot, 0);
		lastQueued = a_revision;
		return true;
	}

	std::shared_ptr<WindFieldSnapshot> WindFieldReadback::Poll(ID3D11DeviceContext* a_context)
	{
		std::shared_ptr<WindFieldSnapshot> result;
		ring.Poll(a_context, [&](const auto& a_slot, auto a_mapped) {
			if (a_slot.serial <= lastPublished)
				return;
			result = std::make_shared<WindFieldSnapshot>(a_slot.meta);
			for (unsigned i = 0; i < kWindCascadeCount; ++i) {
				auto& grid = result->cascades[i];
				grid.cells.resize(static_cast<std::size_t>(grid.width) * grid.width * grid.height);
				for (unsigned z = 0; z < grid.height; ++z)
					for (unsigned y = 0; y < grid.width; ++y)
						std::memcpy(&grid.cells[(static_cast<std::size_t>(z) * grid.width + y) * grid.width],
							static_cast<const std::byte*>(a_mapped[i].pData) + z * a_mapped[i].DepthPitch + y * a_mapped[i].RowPitch,
							grid.width * sizeof(grid.cells[0]));
			}
			lastPublished = a_slot.serial;
		});
		return result;
	}

	void WindFieldReadback::Reset() noexcept
	{
		ring.Reset();
		lastQueued = 0;
	}
}
