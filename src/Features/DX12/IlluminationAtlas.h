#pragma once

#include "IlluminationGeometry.h"
#include "IlluminationTextures.h"
#include "Utils/ContentHash.h"

#include <deque>
#include <span>

namespace globals
{
	struct FrameBuffer;
}

namespace DX12Native
{
	struct CharacterSurface;

	/** @brief Immutable alpha samples shared by the visibility, guide and indirect queues. */
	struct CutoutSet
	{
		std::weak_ptr<const IlluminationGeometry> geometry;
		winrt::com_ptr<ID3D12Resource> stationary, moving;
		std::shared_ptr<DX12::IlluminationTextures> textures;
		bool staticReady = false;
		uint64_t staticRevision = 0;
		std::shared_ptr<const void> stationaryPage, movingPage;

		/** @brief Bind the two immutable tables, using a valid address for unused roots. */
		void Bind(ID3D12GraphicsCommandList* list, UINT root, D3D12_GPU_VIRTUAL_ADDRESS unused) const;
	};

	/** @brief Prepare alpha independently of the optional offscreen color atlas. */
	class CutoutCache
	{
	public:
		/** @brief Publish resolved cutouts in this frame's exact hit directory order. */
		std::shared_ptr<const CutoutSet> Update(ID3D12Device* device, const std::shared_ptr<const IlluminationGeometry>& geometry,
			const std::vector<std::string>& movingPaths);

	private:
		struct Table
		{
			struct Page
			{
				winrt::com_ptr<ID3D12Resource> buffer;
				size_t uploaded = 0;
			};
			std::deque<std::shared_ptr<Page>> pages;
			std::shared_ptr<Page> current;
			std::deque<uint32_t> pending;
			std::vector<uint32_t> words;
			std::unordered_map<std::string, uint32_t> offsets;
			winrt::com_ptr<ID3D12Resource> buffer;

			void Reset(const std::vector<std::string>& paths);
			void Update(ID3D12Device* device, DX12::IlluminationTextures& textures, const std::vector<std::string>& paths);
		};
		Table stationary, moving;
		std::vector<std::string> paths;
		std::shared_ptr<const CutoutSet> published;
	};

	/** @brief Scratch resources owned by one fence-protected illumination submission. */
	struct HitUpload
	{
		struct MovingKey
		{
			std::shared_ptr<const DX12::IlluminationCapture> material;
			uint32_t geometry = kHitNoResource;
			bool useUV = false, lamp = false;
			winrt::com_ptr<ID3D12Resource> positions, indices;
		};
		winrt::com_ptr<ID3D12Resource> camera, moving, lights, materials, tiles;
		winrt::com_ptr<ID3D12DescriptorHeap> heap;
		std::shared_ptr<const void> clusters;
		std::weak_ptr<const IlluminationGeometry> boundGeometry;
		uint64_t materialsRevision = 0;
		Util::ContentHash::Hash128 materialIdentity{};
		SIZE_T descriptors = 0;
		std::vector<MovingKey> movingKeys;
		std::vector<std::string> movingPaths;
		std::vector<uint8_t> movingPanes;
		std::vector<HitTexture> movingRecords;
		std::vector<uint8_t> movingReady;
		uint64_t movingEpoch = 0;
		HitCoverage movingCoverage;
		bool movingDirty = true;

		/** @brief Return a sufficiently large upload buffer, keeping a valid binding for empty ranges. */
		static ID3D12Resource* Reserve(winrt::com_ptr<ID3D12Resource>& storage, ID3D12Device* device, size_t bytes, const wchar_t* name);
		/** @brief Bind identical static pages and per-instance moving indices. Light-only passes need cutouts, glass and any requested native materials. */
		ID3D12Resource* BindGeometry(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE base, const std::shared_ptr<const IlluminationGeometry>& geometry,
			std::span<const CharacterSurface> surfaces, bool reflection, bool lightOnly, bool native = false);
		/** @brief Rebuild the retired slot's moving hit records only for material or layout changes. */
		ID3D12Resource* UpdateMoving(ID3D12Device* device);
	};

	/** @brief Queue-ordered base tiles and replaceable detail mips selected by projected coverage. */
	class IlluminationAtlas
	{
	public:
		/** @brief Panes limits the tiles to surfaces that tint light, for passes that shade nothing else. */
		enum class Content
		{
			Everything,
			Panes
		};
		explicit IlluminationAtlas(Content mode = Content::Everything) :
			content(mode) {}
		/** @brief Publish available material averages and upload newly available texture tiles. */
		ID3D12Resource* Update(ID3D12Device* device, ID3D12GraphicsCommandList* list, HitUpload& slot, uint32_t scope,
			const std::shared_ptr<const IlluminationGeometry>& geometry, DX12::IlluminationTextures& textures,
			const globals::FrameBuffer* camera = nullptr, uint32_t height = 0);

	private:
		struct Detail
		{
			uint32_t tile, requested;
			uint32_t side = 0, mip = 0;
			bool resolved = false;
		};
		struct Copy
		{
			uint32_t destination;
			std::shared_ptr<const DX12::IlluminationTexture> image;
		};

		void Plan(const IlluminationGeometry* geometry, const HitUpload& slot, const globals::FrameBuffer& camera, uint32_t height);
		void Publish(ID3D12Device* device, ID3D12GraphicsCommandList* list, HitUpload& slot, size_t count,
			std::span<const Copy> uploads, bool complete);

		Content content;
		winrt::com_ptr<ID3D12Resource> buffer;
		std::weak_ptr<const IlluminationGeometry> published;
		std::vector<HitTexture> records, combined;
		std::unordered_map<std::string, Detail> details;
		std::deque<std::string> requested;
		uint32_t detailCapacity = 0, untilPlan = 0;
		std::deque<uint32_t> pending;
		std::unordered_map<std::string, HitTexture> resident;
		uint32_t currentScope = 0, capacity = 0, used = 0;
		uint64_t revision = 0, epoch = 1;
	};
}
