#include "IlluminationAtlas.h"
#include "DX12NativeCharacterCasters.h"
#include "IlluminationCapture.h"
#include "IlluminationCrop.h"
#include "NativeResourceUpload.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <bit>
#include <directx/d3dx12.h>

namespace DX12Native
{
	namespace
	{
		constexpr size_t kTileBytes = sizeof(DX12::IlluminationTexture::pixels);
		constexpr uint32_t kMaxTiles = 8192, kMaxPaneTiles = 1024;
		constexpr size_t kAlphaWords = kHitTextureSide * kHitTextureSide / sizeof(uint32_t);
		constexpr size_t kMaxRequestsPerFrame = 128;
		constexpr size_t kUploadBytesPerFrame = kTileBytes * kMaxRequestsPerFrame;
		constexpr size_t kAlphaPages = 3;
		constexpr float kNeutral = 0.18f;
		constexpr HitTexture kUnresolved{ { kNeutral, kNeutral, kNeutral }, kHitNoResource };
		// All valid RMAOS channels are UNORM. A missing map leaves the original material intact.
		constexpr HitTexture kUnresolvedResponse{ { -1, -1, -1 }, kHitNoResource };

		HitTexture Unresolved(std::string_view path)
		{
			return path.ends_with(DX12::IlluminationCrop::kResponseSuffix) ? kUnresolvedResponse : kUnresolved;
		}

		static_assert(DX12::IlluminationTexture::kSide == kHitTextureSide);
		static_assert(DX12::IlluminationTexture::kMaskSide == kHitMaskSide && DX12::IlluminationTexture::kMaskCoarseSide == kHitMaskCoarseSide);

		std::span<const std::byte> TileContent(const DX12::IlluminationTexture& texture)
		{
			return texture.mask.empty() ? std::as_bytes(std::span(texture.pixels)) : std::as_bytes(std::span(texture.mask));
		}

		uint32_t TileCount(const DX12::IlluminationTexture& texture)
		{
			return uint32_t((TileContent(texture).size() + kTileBytes - 1) / kTileBytes);
		}
	}

	void CutoutSet::Bind(ID3D12GraphicsCommandList* list, UINT root, D3D12_GPU_VIRTUAL_ADDRESS unused) const
	{
		list->SetComputeRootShaderResourceView(root, stationary ? stationary->GetGPUVirtualAddress() : unused);
		list->SetComputeRootShaderResourceView(root + 1, moving ? moving->GetGPUVirtualAddress() : unused);
	}

	void CutoutCache::Table::Reset(const std::vector<std::string>& paths)
	{
		Table next;
		next.pages = std::move(pages);
		for (const auto& page : next.pages)
			page->uploaded = 0;
		for (uint32_t i = 0; i < paths.size(); ++i) {
			const auto& path = paths[i];
			if (!path.contains('|') || path.ends_with(DX12::IlluminationCrop::kMaskSuffix) || path.ends_with(DX12::IlluminationCrop::kResponseSuffix))
				continue;
			if (next.words.empty())
				next.words.resize(paths.size(), kHitNoResource);
			const auto found = offsets.find(path);
			if (found == offsets.end()) {
				next.pending.push_back(i);
				continue;
			}
			// A new TLAS can reorder material rows faster than the decode queue can refill them.
			if (found->second != kHitNoResource) {
				const auto first = words.begin() + found->second;
				const auto offset = uint32_t(next.words.size());
				next.words[i] = uint32_t(offset * sizeof(uint32_t));
				next.words.insert(next.words.end(), first, first + kAlphaWords);
				next.offsets.emplace(path, offset);
			} else {
				next.offsets.emplace(path, kHitNoResource);
			}
		}
		*this = std::move(next);
	}

	void CutoutCache::Table::Update(ID3D12Device* device, DX12::IlluminationTextures& textures, const std::vector<std::string>& paths)
	{
		if (words.empty() || (pending.empty() && buffer))
			return;
		const auto before = words.size();
		const auto attempts = std::min(pending.size(), kMaxRequestsPerFrame);
		for (size_t i = 0; i < attempts; ++i) {
			const auto id = pending.front();
			pending.pop_front();
			const auto texture = textures.Request(paths[id]);
			if (!texture) {
				pending.push_back(id);
				continue;
			}
			if (!texture->valid) {
				offsets.emplace(paths[id], kHitNoResource);
				continue;
			}
			if ((words.size() - paths.size()) / kAlphaWords >= kMaxTiles)
				continue;
			const auto offset = words.size();
			words.resize(offset + kAlphaWords);
			words[id] = uint32_t(offset * sizeof(uint32_t));
			offsets.emplace(paths[id], uint32_t(offset));
			for (size_t j = 0; j < kAlphaWords; ++j)
				words[offset + j] = texture->AlphaWord(j);
		}
		if (before == words.size() && buffer)
			return;
		// Every queued hit shader retains its page, so only a retired page may accept appended masks.
		const auto retired = std::ranges::find_if(pages, [](const auto& page) { return page.use_count() == 1; });
		auto page = retired == pages.end() ? std::make_shared<Page>() : *retired;
		if (retired == pages.end()) {
			if (pages.size() == kAlphaPages)
				pages.pop_front();
			pages.push_back(page);
		}
		const auto bytes = words.size() * sizeof(uint32_t);
		if (!page->buffer || bytes > page->buffer->GetDesc().Width)
			page->uploaded = 0;
		auto* data = HitUpload::Reserve(page->buffer, device, bytes, L"RaytracedIllumination::CutoutAlpha");
		const auto header = paths.size() * sizeof(uint32_t);
		const auto start = std::max(header, page->uploaded);
		Util::NativeUploadMapping mapping(data);
		mapping.Write(0, words.data(), header);
		if (bytes > start)
			mapping.Write(start, words.data() + start / sizeof(uint32_t), bytes - start);
		TracyPlot("DX12.Illumination.AlphaUploadBytes", int64_t(header + bytes - start));
		page->uploaded = bytes;
		buffer = page->buffer;
		current = std::move(page);
	}

	std::shared_ptr<const CutoutSet> CutoutCache::Update(ID3D12Device* device, const std::shared_ptr<const IlluminationGeometry>& geometry,
		const std::vector<std::string>& movingPaths)
	{
		ZoneScopedN("DX12::Illumination::CutoutAlpha");
		auto textures = published ? published->textures : std::make_shared<DX12::IlluminationTextures>();
		const bool changed = !published || published->geometry.owner_before(geometry) || geometry.owner_before(published->geometry);
		if (changed) {
			if (geometry) {
				const auto previous = published ? published->geometry.lock() : nullptr;
				if (!previous || previous->paths != geometry->paths)
					stationary.Reset(geometry->paths);
			} else {
				stationary = {};
			}
		}
		if (paths != movingPaths) {
			paths = movingPaths;
			moving.Reset(paths);
		}
		if (geometry)
			stationary.Update(device, *textures, geometry->paths);
		moving.Update(device, *textures, paths);
		const bool ready = stationary.pending.empty();
		TracyPlot("DX12.Illumination.PendingCutouts", int64_t(stationary.pending.size() + moving.pending.size()));
		if (changed || published->stationary != stationary.buffer || published->moving != moving.buffer || published->staticReady != ready) {
			auto revision = published ? published->staticRevision : 0;
			if (!published || published->stationary != stationary.buffer)
				++revision;
			published = std::make_shared<CutoutSet>(geometry, stationary.buffer, moving.buffer, textures, ready, revision, stationary.current, moving.current);
		}
		return published;
	}

	ID3D12Resource* HitUpload::BindGeometry(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE base,
		const std::shared_ptr<const IlluminationGeometry>& geometry, std::span<const CharacterSurface> surfaces, bool reflection, bool lightOnly, bool native)
	{
		const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		uint32_t next = 0;
		const auto bindRaw = [&](ID3D12Resource* resource) {
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			view.Format = DXGI_FORMAT_R32_TYPELESS;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			view.Buffer.NumElements = UINT(resource->GetDesc().Width / sizeof(uint32_t));
			device->CreateShaderResourceView(resource, &view, CD3DX12_CPU_DESCRIPTOR_HANDLE(base, next++, step));
		};
		const bool sameHeap = descriptors == base.ptr;
		descriptors = base.ptr;
		if (geometry) {
			if (sameHeap && boundGeometry.lock() == geometry) {
				next = uint32_t(geometry->pages.size());
			} else {
				for (const auto& page : geometry->pages)
					bindRaw(page.get());
				boundGeometry = geometry;
			}
		} else {
			boundGeometry.reset();
		}
		if (movingKeys.size() != surfaces.size()) {
			movingDirty = true;
			movingKeys.resize(surfaces.size());
		}
		size_t reused = 0;
		for (size_t i = 0; i < surfaces.size(); ++i) {
			const auto& surface = surfaces[i];
			auto& key = movingKeys[i];
			const auto& capture = surface.illumination;
			uint32_t index = kHitNoResource;
			const bool textured = capture && capture->NeedsHitUVs(native);
			if ((!lightOnly || textured) && surface.renderPositions && surface.renderIndices && next + 2 <= kHitGeometrySlots) {
				index = next;
				if (sameHeap && key.geometry == index && key.positions == surface.renderPositions && key.indices == surface.renderIndices) {
					next += 2;
					++reused;
				} else {
					bindRaw(surface.renderPositions.get());
					bindRaw(surface.renderIndices.get());
				}
			}
			const bool uv = index != kHitNoResource && (reflection || textured) &&
			                capture && capture->packedUVs.size() == surface.vertexCount;
			if (key.material != capture || key.geometry != index || key.useUV != uv || key.lamp != surface.lamp) {
				movingDirty = true;
				key.material = capture;
				key.geometry = index;
				key.useUV = uv;
				key.lamp = surface.lamp;
			}
			if (index != kHitNoResource) {
				key.positions = surface.renderPositions;
				key.indices = surface.renderIndices;
			} else {
				key.positions = nullptr;
				key.indices = nullptr;
			}
		}
		TracyPlot("DX12.Illumination.ReusedMoverViews", int64_t(reused));
		return UpdateMoving(device);
	}

	ID3D12Resource* HitUpload::Reserve(winrt::com_ptr<ID3D12Resource>& storage, ID3D12Device* device, size_t bytes, const wchar_t* name)
	{
		if (!storage || storage->GetDesc().Width < bytes) {
			const auto allocation = std::bit_ceil(std::max<size_t>(bytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT));
			storage = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, CD3DX12_RESOURCE_DESC::Buffer(allocation),
				D3D12_RESOURCE_STATE_GENERIC_READ, name);
		}
		return storage.get();
	}

	ID3D12Resource* HitUpload::UpdateMoving(ID3D12Device* device)
	{
		TracyPlot("DX12.Illumination.MovingHitCache", int64_t(!movingDirty && !movingKeys.empty()));
		if (!movingDirty)
			return moving.get();
		HitDirectory directory;
		directory.instances.reserve(movingKeys.size());
		directory.parts.reserve(movingKeys.size());
		size_t uvBytes = 0;
		for (const auto& key : movingKeys) {
			directory.Append(key.material.get(), key.geometry, key.useUV ? uint32_t(uvBytes) : kHitNoResource, key.lamp);
			if (key.useUV)
				uvBytes += key.material->packedUVs.size() * sizeof(uint32_t);
		}
		auto* buffer = Reserve(moving, device, directory.Bytes() + uvBytes, L"RaytracedIllumination::MovingInstances");
		if (uvBytes) {
			Util::NativeUploadMapping mapping(buffer);
			for (size_t i = 0; i < directory.instances.size(); ++i) {
				auto& offset = directory.instances[i].offset;
				if (offset == kHitNoResource)
					continue;
				offset += uint32_t(directory.Bytes());
				const auto& packed = movingKeys[i].material->packedUVs;
				mapping.Write(offset, packed.data(), packed.size() * sizeof(uint32_t));
			}
		}
		if (directory.Bytes())
			directory.Upload(buffer);
		if (movingPaths != directory.paths || movingPanes != directory.panes) {
			movingPaths = std::move(directory.paths);
			movingPanes = std::move(directory.panes);
			materialsRevision = 0;
		}
		movingDirty = false;
		return buffer;
	}

	ID3D12Resource* IlluminationAtlas::Update(ID3D12Device* device, ID3D12GraphicsCommandList* list, HitUpload& slot, uint32_t scope,
		const std::shared_ptr<const IlluminationGeometry>& geometry, DX12::IlluminationTextures& textures)
	{
		if (!buffer) {
			const auto budget = VideoMemoryBudget::Query(device, 0).effectiveBytes;
			capacity = uint32_t(std::min<uint64_t>(content == Content::Panes ? kMaxPaneTiles : kMaxTiles, budget / kTileBytes));
			if (capacity)
				buffer = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, CD3DX12_RESOURCE_DESC::Buffer(capacity * kTileBytes),
					D3D12_RESOURCE_STATE_COMMON, L"RaytracedIllumination::DiffuseTiles");
		}

		const auto count = geometry ? geometry->paths.size() : 0;
		// A new TLAS, including a foliage refit, need not invalidate an identical material table.
		if (currentScope == scope && geometry && (published.owner_before(geometry) || geometry.owner_before(published))) {
			const auto previous = published.lock();
			if (previous && previous->paths == geometry->paths && previous->panes == geometry->panes)
				published = geometry;
		}
		if (currentScope != scope || published.owner_before(geometry) || geometry.owner_before(published)) {
			++revision;
			// Full atlases retain existing tiles across TLAS rebuilds. New materials still publish their average.
			if (currentScope != scope) {
				resident.clear();
				currentScope = scope;
				used = 0;
			}
			published = geometry;
			pending.clear();
			records.resize(count);
			for (uint32_t i = 0; i < count; ++i) {
				const auto& path = geometry->paths[i];
				const auto found = resident.find(path);
				if (found != resident.end()) {
					records[i] = found->second;
					continue;
				}
				records[i] = Unresolved(path);
				if (geometry->panes[i])
					pending.push_front(i);
				else if (content == Content::Everything)
					pending.push_back(i);
			}
		}

		if (slot.materialsRevision && slot.materialsRevision == revision)
			return buffer ? buffer.get() : slot.materials.get();

		const uint32_t start = used;
		std::vector<std::shared_ptr<const DX12::IlluminationTexture>> uploads;
		size_t requests = 0;
		const auto resolve = [&](const std::string& path, HitTexture& record) {
			if (const auto found = resident.find(path); found != resident.end()) {
				record = found->second;
				return true;
			}
			if (requests >= kMaxRequestsPerFrame)
				return false;
			++requests;
			auto texture = textures.Request(path);
			if (!texture)
				return false;
			if (texture->valid) {
				record.average = texture->average;
				if (const auto tiles = TileCount(*texture); tiles <= capacity - used) {
					if ((used - start + tiles) * kTileBytes > kUploadBytesPerFrame)
						return false;
					record.tile = used;
					used += tiles;
					uploads.push_back(std::move(texture));
				}
			}
			if (resident.size() < kMaxTiles * 2)
				resident.emplace(path, record);
			return true;
		};
		records.resize(count);
		bool movingReady = true;
		for (size_t i = 0; i < slot.movingPaths.size(); ++i) {
			auto& record = records.emplace_back(Unresolved(slot.movingPaths[i]));
			if (content == Content::Everything || slot.movingPanes[i])
				movingReady &= resolve(slot.movingPaths[i], record);
		}
		const size_t attempts = std::min(pending.size(), kMaxRequestsPerFrame - requests);
		for (size_t i = 0; i < attempts; ++i) {
			const auto id = pending.front();
			pending.pop_front();
			if (!resolve(geometry->paths[id], records[id]))
				pending.push_back(id);
		}

		const auto bytes = records.size() * sizeof(HitTexture);
		const bool newData = !slot.materials || slot.materials->GetDesc().Width < bytes;
		auto* materials = HitUpload::Reserve(slot.materials, device, bytes, L"RaytracedIllumination::Materials");
		if (bytes) {
			const auto identity = Util::ContentHash::HashBytes(records.data(), bytes);
			if (newData || identity != slot.materialIdentity) {
				Util::WriteNativeUpload(materials, records.data(), bytes);
				slot.materialIdentity = identity;
			}
		}
		slot.materialsRevision = movingReady && pending.empty() ? revision : 0;
		if (!uploads.empty()) {
			const auto tileBytes = (used - start) * kTileBytes;
			TracyPlot("DX12.Illumination.TileUploadBytes", int64_t(tileBytes));
			auto* upload = HitUpload::Reserve(slot.tiles, device, tileBytes, L"RaytracedIllumination::TileUpload");
			{
				Util::NativeUploadMapping mapping(upload);
				size_t offset = 0;
				for (const auto& texture : uploads) {
					const auto tile = TileContent(*texture);
					mapping.Write(offset, tile.data(), tile.size());
					offset += TileCount(*texture) * kTileBytes;
				}
			}
			list->CopyBufferRegion(buffer.get(), start * kTileBytes, upload, 0, tileBytes);
			const auto readable = CD3DX12_RESOURCE_BARRIER::Transition(buffer.get(),
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			list->ResourceBarrier(1, &readable);
		}
		return buffer ? buffer.get() : materials;
	}
}
