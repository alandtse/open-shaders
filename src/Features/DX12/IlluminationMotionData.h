#pragma once

#include "IlluminationCapture.h"

#include <d3d12.h>
#include <span>

namespace DX12Native
{
	/** @brief Keep static material IDs and BLAS addresses intact when grouping instance transforms for motion. */
	struct VegetationInstances
	{
		using Instance = D3D12_RAYTRACING_INSTANCE_DESC;
		struct Record
		{
			Instance desc;
			DX12::VegetationMotion motion;
		};
		static_assert(sizeof(Record) == 112);
		std::vector<Record> grass, trees;
		std::vector<Instance> fixed;
		bool hasTrunks = false, hasBillboards = false;

		/** @brief Partition during TLAS publication, never during a frame update. */
		void Append(std::span<const Instance> descriptors, const DX12::VegetationMotion* motion)
		{
			if (!motion) {
				fixed.insert(fixed.end(), descriptors.begin(), descriptors.end());
				return;
			}
			hasTrunks |= motion->kind == DX12::VegetationMotion::Trunk;
			hasBillboards |= motion->kind == DX12::VegetationMotion::Billboard;
			auto& group = motion->kind == DX12::VegetationMotion::Grass ? grass : trees;
			for (const auto& desc : descriptors)
				group.push_back({ desc, *motion });
		}

		static constexpr UINT kRow = 64;
		[[nodiscard]] UINT MovingCount() const { return UINT(grass.size() + trees.size()); }
		[[nodiscard]] UINT Rows() const { return (MovingCount() + kRow - 1) / kRow; }
		/** @brief Pad in front so the immutable static tail starts just after the final texture row. */
		[[nodiscard]] UINT First() const { return Rows() * kRow - MovingCount(); }
	};
}
