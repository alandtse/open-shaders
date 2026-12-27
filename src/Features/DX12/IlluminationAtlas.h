#pragma once

#include "IlluminationGeometry.h"
#include "IlluminationTextures.h"

#include <deque>
#include <span>

namespace DX12Native
{
	/** @brief Scratch resources owned by one fence-protected illumination submission. */
	struct HitUpload
	{
		winrt::com_ptr<ID3D12Resource> camera, moving, lights, materials, tiles;
		winrt::com_ptr<ID3D12DescriptorHeap> heap;
		std::shared_ptr<const void> clusters;

		/** @brief Return a sufficiently large upload buffer, keeping a valid binding for empty ranges. */
		static ID3D12Resource* Reserve(winrt::com_ptr<ID3D12Resource>& storage, ID3D12Device* device, size_t bytes, const wchar_t* name);
	};

	/** @brief Append-only texture tiles shared by all submissions on one command queue. */
	class IlluminationAtlas
	{
	public:
		/** @brief Publish available material averages and upload newly available texture tiles. */
		ID3D12Resource* Update(ID3D12Device* device, ID3D12GraphicsCommandList* list, HitUpload& slot, uint32_t scope,
			const std::shared_ptr<const IlluminationGeometry>& geometry, std::span<const std::string> moving);

	private:
		DX12::IlluminationTextures textures;
		winrt::com_ptr<ID3D12Resource> buffer;
		std::weak_ptr<const IlluminationGeometry> published;
		std::vector<HitTexture> records;
		std::deque<uint32_t> pending;
		std::unordered_map<std::string, HitTexture> resident;
		uint32_t currentScope = 0, capacity = 0, used = 0;
	};
}
