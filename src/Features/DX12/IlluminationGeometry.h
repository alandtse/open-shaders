#pragma once

#include "../../../package/Shaders/Common/IlluminationHit.hlsli"
#include "DX12MeshKey.h"

#include <DirectXCollision.h>
#include <d3d12.h>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <winrt/base.h>

namespace DX12
{
	struct IlluminationCapture;
}

namespace DX12Native
{
	struct SceneInputs;

	/** @brief Texture references sharing one world-space bound for projected mip selection. */
	struct HitCoverage
	{
		struct Range
		{
			DirectX::BoundingBox bounds;
			uint32_t first = 0, count = 0;
		};
		std::vector<Range> ranges;
		std::vector<uint32_t> textures;
		bool hasThinSheet = false;
	};

	/** @brief Byte offsets in this directory are local to one exact TLAS publication. */
	struct HitDirectory
	{
		std::vector<HitInstance> instances;
		std::vector<HitPart> parts;
		std::vector<HitPhysical> physical;
		HitCoverage coverage;
		std::vector<std::string> paths;
		std::vector<uint8_t> panes;
		std::unordered_map<std::string, uint32_t> indices;

		/** @brief Add a directory entry in the order used by its TLAS. Without a lamp, a glowing surface keeps its light in bounces. */
		void Append(const DX12::IlluminationCapture* capture, uint32_t geometry, uint32_t offset, bool lamp = true);
		/** @brief Return the contiguous directory size before dynamic UV data. */
		size_t Bytes() const { return instances.size() * sizeof(HitInstance) + parts.size() * sizeof(HitPart) + physical.size() * sizeof(HitPhysical); }
		/** @brief Write the directory to a CPU-visible upload buffer. */
		void Upload(ID3D12Resource* buffer);
	};

	/** @brief Immutable triangle pages can outlive a TLAS and be shared across placement changes. */
	struct IlluminationGeometry
	{
		struct Slice
		{
			uint32_t page, offset;
			DirectX::BoundingBox bounds;
			uint32_t attributes = 0, attributeFlags = 0;
		};
		std::unordered_map<Util::ContentHash::Hash128, Slice, DX12::MeshKeyHash> meshes;
		std::vector<winrt::com_ptr<ID3D12Resource>> pages;
		HitCoverage coverage;
		std::vector<std::string> paths;
		/** @brief Marks the paths of surfaces that tint the light behind them. */
		std::vector<uint8_t> panes;
		winrt::com_ptr<ID3D12Resource> directory;

		/** @brief Reuse resident pages and record copies for newly referenced mesh data. */
		static std::shared_ptr<const IlluminationGeometry> Build(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
			const SceneInputs& inputs, const IlluminationGeometry* previous, std::vector<winrt::com_ptr<ID3D12Resource>>& staging);
	};
}
