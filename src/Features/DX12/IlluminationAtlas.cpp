#include "IlluminationAtlas.h"
#include "DX12NativeCharacterCasters.h"
#include "IlluminationCapture.h"
#include "IlluminationCrop.h"
#include "NativeResourceUpload.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <stdexcept>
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
		constexpr size_t kDetailBudget = 128 * VideoMemoryBudget::kMiB;
		constexpr uint32_t kDetailRefresh = 24, kDetailRequests = 16;
		constexpr uint32_t kDetailHeadroomDivisor = 8;
		constexpr uint32_t kLargestSide = DX12::IlluminationTexture::kMaxSide;
		constexpr size_t kDetailUpload = kLargestSide * kLargestSide * sizeof(uint32_t);
		constexpr uint32_t DetailTiles(uint32_t side) { return (side / kHitTextureSide) * (side / kHitTextureSide); }

		float ProjectedSide(const DirectX::BoundingBox& bounds, const globals::FrameBuffer& view, uint32_t height)
		{
			const auto& adjust = view.CameraPosAdjust;
			const auto& m = view.CameraViewProjUnjittered.m;
			const auto& p = bounds.Center;
			const auto& e = bounds.Extents;
			const auto project = [&](size_t row) {
				return m[row][0] * (p.x - adjust.x) + m[row][1] * (p.y - adjust.y) +
				       m[row][2] * (p.z - adjust.z) + m[row][3];
			};
			const auto extent = [&](size_t row) {
				return std::abs(m[row][0]) * e.x + std::abs(m[row][1]) * e.y + std::abs(m[row][2]) * e.z;
			};
			const float w = project(3), farDepth = w + extent(3);
			constexpr float kNear = 0.001f;
			if (!(farDepth > kNear))
				return 0;
			const float dx = extent(0), dy = extent(1);
			const bool visible = std::abs(project(0)) <= farDepth + dx && std::abs(project(1)) <= farDepth + dy;
			const float pixels = float(height) * std::abs(view.CameraProjUnjittered.m[1][1]) *
			                     std::max({ e.x, e.y, e.z }) / std::max(kNear, w);
			if (!std::isfinite(pixels))
				return 0;
			constexpr float kReflectionSide = 128.f, kOffscreenScale = .25f;
			return visible ? std::min(pixels, float(kLargestSide)) : std::min(kReflectionSide, pixels * kOffscreenScale);
		}

		constexpr float kNeutral = 0.18f;
		constexpr HitTexture kUnresolved{ { kNeutral, kNeutral, kNeutral }, kHitNoResource, -1, kHitNoResource, 0, kHitNoResource };
		constexpr HitTexture kUnresolvedMap{ { 0, 0, 0 }, kHitNoResource, -1, kHitNoResource, 0, kHitNoResource };

		HitTexture Unresolved(std::string_view path)
		{
			DX12::IlluminationCrop crop;
			return crop.Parse(path) && (crop.Linear() || crop.glow) ? kUnresolvedMap : kUnresolved;
		}

		static_assert(DX12::IlluminationTexture::kSide == kHitTextureSide);
		static_assert(DX12::IlluminationTexture::kMaskSide == kHitMaskSide && DX12::IlluminationTexture::kMaskCoarseSide == kHitMaskCoarseSide);

		std::span<const std::byte> TileContent(const DX12::IlluminationTexture& texture)
		{
			if (!texture.detail.empty())
				return std::as_bytes(std::span(texture.detail));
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
			DX12::IlluminationCrop crop;
			std::string_view key = path;
			if (!path.contains('|') || !crop.Parse(key) || !crop.alphaWeighted)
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
		auto* result = UpdateMoving(device);
		if (native || reflection) {
			for (size_t i = 0; i < surfaces.size(); ++i) {
				const auto& box = surfaces[i].bounds;
				if (!box.Valid() || !movingKeys[i].useUV) {
					movingCoverage.ranges[i].bounds = DirectX::BoundingBox({ 0, 0, 0 }, { 0, 0, 0 });
					continue;
				}
				const auto center = [&](size_t axis) { return float((box.lower[axis] + box.upper[axis]) * .5); };
				const auto radius = [&](size_t axis) { return float((box.upper[axis] - box.lower[axis]) * .5); };
				movingCoverage.ranges[i].bounds = DirectX::BoundingBox(
					{ center(0), center(1), center(2) }, { radius(0), radius(1), radius(2) });
			}
		}
		return result;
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
			if (key.useUV) {
				uvBytes += key.material->packedUVs.size() * sizeof(uint32_t);
				if (key.material->vertexData.size() == key.material->packedUVs.size() && !key.material->vertexData.empty()) {
					auto& instance = directory.instances.back();
					instance.attributeFlags = std::ranges::any_of(key.material->parts, [](const auto& part) { return bool(part.layers); }) ?
					                              kHitHasWeights : kHitHasColor;
					instance.attributes = uint32_t(uvBytes);
					uvBytes += key.material->vertexData.size() * sizeof(DX12::IlluminationVertex);
				}
			}
		}
		if (directory.Bytes() + uvBytes > UINT32_MAX)
			throw std::length_error("Moving material directory exceeds DXR byte addressing");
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
				auto& instance = directory.instances[i];
				if (instance.attributeFlags) {
					const auto& attributes = movingKeys[i].material->vertexData;
					instance.attributes += uint32_t(directory.Bytes());
					mapping.Write(instance.attributes, attributes.data(), attributes.size() * sizeof(DX12::IlluminationVertex));
				}
			}
		}
		if (directory.Bytes())
			directory.Upload(buffer);
		if (movingPaths != directory.paths || movingPanes != directory.panes) {
			movingPaths = std::move(directory.paths);
			movingPanes = std::move(directory.panes);
			movingEpoch = 0;
			materialsRevision = 0;
		}
		movingCoverage = std::move(directory.coverage);
		movingDirty = false;
		return buffer;
	}

	void IlluminationAtlas::Plan(const IlluminationGeometry* geometry, const HitUpload& slot, const globals::FrameBuffer& camera, uint32_t height)
	{
		ZoneScopedN("DX12::Illumination::PlanMips");
		struct Candidate
		{
			const std::string* path;
			float score;
			uint32_t side;
		};
		std::vector<Candidate> candidates;
		const auto gather = [&](const HitCoverage& coverage, const std::vector<std::string>& paths, float priority) {
			std::vector<float> projected(paths.size());
			for (const auto& range : coverage.ranges) {
				const auto pixels = ProjectedSide(range.bounds, camera, height);
				if (pixels <= kHitTextureSide)
					continue;
				for (uint32_t j = 0; j < range.count; ++j) {
					const auto id = coverage.textures[range.first + j];
					projected[id] = std::max(projected[id], pixels);
				}
			}
			for (size_t i = 0; i < projected.size(); ++i) {
				if (!projected[i])
					continue;
				const auto& path = paths[i];
				const auto base = resident.find(path);
				if (base != resident.end() && base->second.averageAlpha < 0)
					continue;
				constexpr float kResponsePriority = 1.25f, kNormalPriority = 1.125f;
				const float weight = path.ends_with(DX12::IlluminationCrop::kResponseSuffix) ? kResponsePriority :
				                     path.ends_with(DX12::IlluminationCrop::kNormalSuffix) ? kNormalPriority : 1.f;
				const auto side = std::bit_ceil(uint32_t(std::ceil(projected[i])));
				candidates.push_back({ &path, projected[i] * priority * weight, side });
			}
		};
		constexpr float kMovingPriority = 1.5f;
		if (geometry)
			gather(geometry->coverage, geometry->paths, 1.f);
		gather(slot.movingCoverage, slot.movingPaths, kMovingPriority);
		std::ranges::sort(candidates, [](const auto& a, const auto& b) {
			return a.score > b.score || (a.score == b.score && *a.path < *b.path);
		});

		// Geometric partitions preserve a pool for small background textures even when the camera is inside a large mesh.
		struct Pool
		{
			uint32_t start = 0, stride = 0, available = 0, cursor = 0;
			std::vector<uint8_t> taken;
		};
		constexpr size_t kPools = std::bit_width(kLargestSide / kHitTextureSide) - 1;
		std::array<Pool, kPools> pools{};
		uint32_t remaining = detailCapacity;
		for (size_t i = 0; i < kPools; ++i) {
			auto& pool = pools[i];
			pool.start = capacity + detailCapacity - remaining;
			pool.stride = DetailTiles(kLargestSide >> i);
			pool.available = (i + 1 == kPools ? remaining : remaining / 2) / pool.stride;
			pool.taken.resize(pool.available);
			remaining -= pool.available * pool.stride;
		}
		decltype(details) next;
		requested.clear();
		for (const auto& candidate : candidates) {
			const auto& path = *candidate.path;
			if (next.contains(path))
				continue;
			auto side = candidate.side;
			while (side > kHitTextureSide) {
				auto& pool = pools[std::countr_zero(kLargestSide / side)];
				if (!pool.available) {
					side /= 2;
					continue;
				}
				--pool.available;
				auto& record = next.emplace(path, Detail{ kHitNoResource, side }).first->second;
				const auto prior = details.find(path);
				if (prior != details.end() && prior->second.requested == side) {
					record = prior->second;
					pool.taken[(record.tile - pool.start) / pool.stride] = 1;
				}
				if (!record.resolved)
					requested.push_back(path);
				break;
			}
		}
		bool changed = next.size() != details.size();
		for (auto& [path, record] : next) {
			if (record.tile != kHitNoResource)
				continue;
			auto& pool = pools[std::countr_zero(kLargestSide / record.requested)];
			while (pool.taken[pool.cursor])
				++pool.cursor;
			record.tile = pool.start + pool.cursor++ * pool.stride;
			changed = true;
		}
		details = std::move(next);
		if (changed)
			++revision;
		if (geometry)
			std::stable_partition(pending.begin(), pending.end(), [&](uint32_t i) { return details.contains(geometry->paths[i]); });
#ifdef TRACY_ENABLE
		size_t bytes = 0;
		for (const auto& entry : details)
			bytes += DetailTiles(entry.second.side) * kTileBytes;
		TracyPlot("DX12.Illumination.DetailResidentBytes", int64_t(bytes));
		TracyPlot("DX12.Illumination.UnavailableMaps", int64_t(std::ranges::count_if(resident, [](const auto& entry) {
			return entry.second.mip == kHitMissingTexture;
		})));
#endif
		untilPlan = kDetailRefresh - 1;
	}

	void IlluminationAtlas::Publish(ID3D12Device* device, ID3D12GraphicsCommandList* list, HitUpload& slot, size_t count,
		std::span<const Copy> uploads, bool complete)
	{
		combined = records;
		if (!details.empty()) {
			const auto geometry = published.lock();
			for (size_t i = 0; i < combined.size(); ++i) {
				const auto& path = i < count ? geometry->paths[i] : slot.movingPaths[i - count];
				const auto it = details.find(path);
				if (it == details.end() || !it->second.side)
					continue;
				auto& record = combined[i];
				if (record.averageAlpha < 0)
					continue;
				record.detailTile = it->second.tile;
				record.side = it->second.side;
				record.mip = it->second.mip;
			}
		}
		const auto bytes = combined.size() * sizeof(HitTexture);
		const bool newData = !slot.materials || slot.materials->GetDesc().Width < bytes;
		auto* materials = HitUpload::Reserve(slot.materials, device, bytes, L"RaytracedIllumination::Materials");
		if (bytes) {
			const auto identity = Util::ContentHash::HashBytes(combined.data(), bytes);
			if (newData || identity != slot.materialIdentity) {
				Util::WriteNativeUpload(materials, combined.data(), bytes);
				slot.materialIdentity = identity;
			}
		}
		slot.materialsRevision = complete ? revision : 0;
		if (uploads.empty())
			return;
		size_t tileBytes = 0;
		for (const auto& copy : uploads)
			tileBytes += TileCount(*copy.image) * kTileBytes;
		TracyPlot("DX12.Illumination.TileUploadBytes", int64_t(tileBytes));
		auto* upload = HitUpload::Reserve(slot.tiles, device, tileBytes, L"RaytracedIllumination::TileUpload");
		{
			Util::NativeUploadMapping mapping(upload);
			size_t offset = 0;
			for (const auto& copy : uploads) {
				const auto tile = TileContent(*copy.image);
				mapping.Write(offset, tile.data(), tile.size());
				offset += TileCount(*copy.image) * kTileBytes;
			}
		}
		size_t offset = 0;
		for (size_t i = 0; i < uploads.size();) {
			const auto to = uploads[i].destination;
			auto tiles = TileCount(*uploads[i++].image);
			while (i < uploads.size() && uploads[i].destination == to + tiles)
				tiles += TileCount(*uploads[i++].image);
			list->CopyBufferRegion(buffer.get(), to * kTileBytes, upload, offset, tiles * kTileBytes);
			offset += tiles * kTileBytes;
		}
		const auto readable = CD3DX12_RESOURCE_BARRIER::Transition(buffer.get(),
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		list->ResourceBarrier(1, &readable);
	}

	ID3D12Resource* IlluminationAtlas::Update(ID3D12Device* device, ID3D12GraphicsCommandList* list, HitUpload& slot, uint32_t scope,
		const std::shared_ptr<const IlluminationGeometry>& geometry, DX12::IlluminationTextures& textures,
		const globals::FrameBuffer* camera, uint32_t height)
	{
		if (!buffer) {
			const auto budget = VideoMemoryBudget::Query(device, 0).effectiveBytes;
			capacity = uint32_t(std::min<uint64_t>(content == Content::Panes ? kMaxPaneTiles : kMaxTiles, budget / kTileBytes));
			if (content == Content::Everything && camera && height)
				detailCapacity = uint32_t(std::min<uint64_t>(kDetailBudget, (budget - capacity * kTileBytes) / kDetailHeadroomDivisor) / kTileBytes);
			if (capacity) {
				try {
					buffer = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, CD3DX12_RESOURCE_DESC::Buffer((capacity + detailCapacity) * kTileBytes),
						D3D12_RESOURCE_STATE_COMMON, L"RaytracedIllumination::MaterialTiles");
				} catch (...) {
					if (!detailCapacity || !Util::CaughtOutOfMemory())
						throw;
					detailCapacity = 0;
					logger::warn("[Raytraced Illumination] Material detail allocation failed. Using base mips.");
					buffer = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, CD3DX12_RESOURCE_DESC::Buffer(capacity * kTileBytes),
						D3D12_RESOURCE_STATE_COMMON, L"RaytracedIllumination::MaterialTiles");
				}
				++revision;
				++epoch;
				published.reset();
				resident.clear();
			}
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
				++epoch;
				details.clear();
				requested.clear();
				untilPlan = 0;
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
				if (geometry->panes[i] || (content == Content::Everything && path.ends_with(DX12::IlluminationCrop::kResponseSuffix)))
					pending.push_front(i);
				else if (content == Content::Everything)
					pending.push_back(i);
			}
		}

		if (detailCapacity && camera && height) {
			if (!untilPlan)
				Plan(geometry.get(), slot, *camera, height);
			else
				--untilPlan;
		}
		if (slot.materialsRevision && slot.materialsRevision == revision && requested.empty())
			return buffer ? buffer.get() : slot.materials.get();

		const uint32_t start = used;
		std::vector<Copy> uploads;
		size_t requests = 0;
		const auto resolve = [&](const std::string& path, HitTexture& record) {
			if (const auto found = resident.find(path); found != resident.end()) {
				record = found->second;
				return true;
			}
			if (requests >= kMaxRequestsPerFrame)
				return false;
			++requests;
			auto texture = textures.Request(path, kHitTextureSide, details.contains(path));
			if (!texture)
				return false;
			if (texture->valid) {
				record.average = texture->average;
				record.averageAlpha = texture->averageAlpha;
				record.mip = texture->mip;
				if (const auto tiles = TileCount(*texture); tiles <= capacity - used) {
					if ((used - start + tiles) * kTileBytes > kUploadBytesPerFrame)
						return false;
					record.tile = used;
					record.side = texture->side;
					uploads.push_back({ used, std::move(texture) });
					used += tiles;
				}
			}
			if (record.averageAlpha < 0)
				record.mip = kHitMissingTexture;
			if (resident.size() < kMaxTiles * 2)
				resident.emplace(path, record);
			return true;
		};
		records.resize(count);
		bool movingReady = true;
		if (slot.movingEpoch != epoch) {
			slot.movingRecords.resize(slot.movingPaths.size());
			slot.movingReady.assign(slot.movingPaths.size(), 0);
			for (size_t i = 0; i < slot.movingPaths.size(); ++i)
				slot.movingRecords[i] = Unresolved(slot.movingPaths[i]);
			slot.movingEpoch = epoch;
		}
		for (size_t i = 0; i < slot.movingPaths.size(); ++i) {
			if (!slot.movingReady[i] && (content == Content::Everything || slot.movingPanes[i])) {
				slot.movingReady[i] = uint8_t(resolve(slot.movingPaths[i], slot.movingRecords[i]));
				movingReady &= slot.movingReady[i] != 0;
			}
			records.push_back(slot.movingRecords[i]);
		}
		const size_t attempts = std::min(pending.size(), kMaxRequestsPerFrame - requests);
		for (size_t i = 0; i < attempts; ++i) {
			const auto id = pending.front();
			pending.pop_front();
			if (!resolve(geometry->paths[id], records[id]))
				pending.push_back(id);
		}

		size_t detailBytes = 0;
		const size_t jobs = std::min<size_t>(requested.size(), kDetailRequests);
		for (size_t i = 0; i < jobs; ++i) {
			auto path = std::move(requested.front());
			requested.pop_front();
			auto& item = details.at(path);
			auto texture = textures.Request(path, item.requested);
			if (!texture) {
				requested.push_back(std::move(path));
				continue;
			}
			const auto bytes = texture->detail.size() * sizeof(uint32_t);
			if (detailBytes + bytes > kDetailUpload) {
				requested.push_front(std::move(path));
				break;
			}
			item.resolved = true;
			if (!texture->valid || !bytes)
				continue;
			detailBytes += bytes;
			item.side = texture->side;
			item.mip = texture->mip;
			uploads.push_back({ item.tile, std::move(texture) });
			++revision;
		}
		Publish(device, list, slot, count, uploads, movingReady && pending.empty() && requested.empty());
		TracyPlot("DX12.Illumination.BaseTileBytes", int64_t(used * kTileBytes));
		TracyPlot("DX12.Illumination.DetailBudgetBytes", int64_t(detailCapacity * kTileBytes));
		TracyPlot("DX12.Illumination.PendingDetail", int64_t(requested.size()));
		TracyPlot("DX12.Illumination.PendingMaterials", int64_t(pending.size()));
		return buffer ? buffer.get() : slot.materials.get();
	}
}
