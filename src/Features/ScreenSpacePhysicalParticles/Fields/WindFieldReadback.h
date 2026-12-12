#pragma once

#include "Utils/StagingReadbackRing.h"
#include "WindFieldLayout.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <vector>

namespace ScreenSpacePhysicalParticles
{
	// XYZ stores velocity in game units/s; alpha marks solid cells, as in the GPU sampler.
	struct WindFieldSnapshot
	{
		struct Cascade
		{
			std::array<float, 3> origin{};
			float cellSize{};
			std::uint32_t width{}, height{};
			std::vector<std::array<float, 4>> cells;
		};
		std::array<Cascade, kWindCascadeCount> cascades;
		std::uint32_t frame{};
		std::uint64_t epoch{};

		/** @brief Blended wind velocity at a_position; w is the covered cascade weight and zero when outside every cascade. */
		std::array<float, 4> Sample(std::array<float, 3> a_position) const noexcept;
	};

	class WindFieldSnapshotMailbox
	{
	public:
		std::shared_ptr<const WindFieldSnapshot> TryRead() const noexcept
		{
			if (busy.test_and_set(std::memory_order_acquire))
				return {};
			auto result = current;
			busy.clear(std::memory_order_release);
			return result;
		}

		bool TryPublish(std::shared_ptr<const WindFieldSnapshot> a_snapshot) noexcept
		{
			if (busy.test_and_set(std::memory_order_acquire))
				return false;
			current.swap(a_snapshot);
			busy.clear(std::memory_order_release);
			return true;
		}

	private:
		mutable std::atomic_flag busy = ATOMIC_FLAG_INIT;
		std::shared_ptr<const WindFieldSnapshot> current;
	};

	class WindFieldReadback
	{
	public:
		bool Queue(ID3D11Device* a_device, ID3D11DeviceContext* a_context,
			const std::array<ID3D11ShaderResourceView*, kWindCascadeCount>& a_views, const WindFieldSnapshot& a_mapping, std::uint64_t a_revision);
		std::shared_ptr<WindFieldSnapshot> Poll(ID3D11DeviceContext* a_context);
		void Reset() noexcept;

	private:
		Util::StagingReadbackRing<ID3D11Texture3D, 3, WindFieldSnapshot, kWindCascadeCount> ring;
		std::array<D3D11_TEXTURE3D_DESC, kWindCascadeCount> stagingDescs{};
		std::uint64_t lastQueued{}, lastPublished{};
	};
}
