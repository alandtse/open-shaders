#include "IlluminationAtlas.h"
#include "IlluminationCapture.h"
#include "NativeResourceUpload.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <directx/d3dx12.h>

namespace DX12Native
{
	namespace
	{
		constexpr size_t kTileBytes = sizeof(DX12::IlluminationTexture::pixels);
		constexpr uint32_t kMaxTiles = 8192;
		constexpr size_t kMaxRequestsPerFrame = 128;
		constexpr float kNeutral = 0.18f;
		constexpr HitTexture kUnresolved{ { kNeutral, kNeutral, kNeutral }, kHitNoResource };
		static_assert(DX12::IlluminationTexture::kSide == kHitTextureSide);
	}

	ID3D12Resource* HitUpload::Reserve(winrt::com_ptr<ID3D12Resource>& storage, ID3D12Device* device, size_t bytes, const wchar_t* name)
	{
		if (!storage || storage->GetDesc().Width < bytes) {
			const auto allocation = std::max<size_t>(bytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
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
			directory.Append(key.material.get(), key.geometry, key.useUV ? uint32_t(uvBytes) : kHitNoResource);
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
		if (movingPaths != directory.paths) {
			movingPaths = std::move(directory.paths);
			materialsRevision = 0;
		}
		movingDirty = false;
		return buffer;
	}

	ID3D12Resource* IlluminationAtlas::Update(ID3D12Device* device, ID3D12GraphicsCommandList* list, HitUpload& slot, uint32_t scope,
		const std::shared_ptr<const IlluminationGeometry>& geometry, std::span<const std::string> moving)
	{
		if (!buffer) {
			const auto budget = VideoMemoryBudget::Query(device, 0).effectiveBytes;
			capacity = uint32_t(std::min<uint64_t>(kMaxTiles, budget / kTileBytes));
			if (capacity)
				buffer = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, CD3DX12_RESOURCE_DESC::Buffer(capacity * kTileBytes),
					D3D12_RESOURCE_STATE_COMMON, L"RaytracedIllumination::DiffuseTiles");
		}

		const auto count = geometry ? geometry->paths.size() : 0;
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
			records.assign(count, kUnresolved);
			for (uint32_t i = 0; i < count; ++i) {
				const auto found = resident.find(geometry->paths[i]);
				if (found != resident.end())
					records[i] = found->second;
				else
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
				if (used < capacity) {
					record.tile = used++;
					uploads.push_back(std::move(texture));
				}
			}
			if (resident.size() < kMaxTiles * 2)
				resident.emplace(path, record);
			return true;
		};
		records.resize(count);
		bool movingReady = true;
		for (const auto& path : moving)
			movingReady &= resolve(path, records.emplace_back(kUnresolved));
		const size_t attempts = std::min(pending.size(), kMaxRequestsPerFrame - requests);
		for (size_t i = 0; i < attempts; ++i) {
			const auto id = pending.front();
			pending.pop_front();
			if (!resolve(geometry->paths[id], records[id]))
				pending.push_back(id);
		}

		const auto bytes = records.size() * sizeof(HitTexture);
		auto* materials = HitUpload::Reserve(slot.materials, device, bytes, L"RaytracedIllumination::Materials");
		if (bytes)
			Util::WriteNativeUpload(materials, records.data(), bytes);
		slot.materialsRevision = movingReady && pending.empty() ? revision : 0;
		if (!uploads.empty()) {
			const auto tileBytes = uploads.size() * kTileBytes;
			auto* upload = HitUpload::Reserve(slot.tiles, device, tileBytes, L"RaytracedIllumination::TileUpload");
			{
				Util::NativeUploadMapping mapping(upload);
				for (size_t i = 0; i < uploads.size(); ++i)
					mapping.Write(i * kTileBytes, uploads[i]->pixels.data(), kTileBytes);
			}
			list->CopyBufferRegion(buffer.get(), start * kTileBytes, upload, 0, tileBytes);
			const auto readable = CD3DX12_RESOURCE_BARRIER::Transition(buffer.get(),
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			list->ResourceBarrier(1, &readable);
		}
		return buffer ? buffer.get() : materials;
	}
}
