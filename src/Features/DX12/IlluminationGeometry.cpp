#include "IlluminationGeometry.h"

#include "../InteriorSun.h"
#include "CharacterCaptureOrder.h"
#include "DX12NativeSceneInputs.h"
#include "DirectLightingPolicy.h"
#include "Globals.h"
#include "IlluminationCapture.h"
#include "IlluminationCrop.h"
#include "NativeResourceUpload.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <DirectXPackedVector.h>
#include <directx/d3dx12.h>
#include <bit>

namespace DX12Native
{
	namespace
	{
		constexpr size_t kMovingDescriptors = 2 * (kMaxMovers + kMoverGroups);
		static_assert(kMovingDescriptors < kHitGeometrySlots);
		constexpr size_t kStaticPages = kHitGeometrySlots - kMovingDescriptors;
		constexpr size_t kPageBytes = 8 * VideoMemoryBudget::kMiB;
		constexpr size_t kMaxGeometryBytes = 512 * VideoMemoryBudget::kMiB;
		struct Triangle
		{
			uint32_t normal, uv[3];
		};
		static_assert(sizeof(Triangle) == 16);

		Triangle PackTriangle(const DX12::Shape& shape, size_t index)
		{
			Triangle triangle{};
			DirectX::XMVECTOR p[3];
			for (size_t j = 0; j < 3; ++j) {
				const auto vertex = shape.indices[index + j];
				if (vertex >= shape.positions.size())
					return {};
				const auto& v = shape.positions[vertex];
				p[j] = DirectX::XMVectorSet(v.x, v.y, v.z, 0);
				const auto uv = shape.alphaBaked ? index + j : vertex;
				if (shape.illumination && uv < shape.illumination->packedUVs.size())
					triangle.uv[j] = shape.illumination->packedUVs[uv];
			}
			const auto n = DirectX::XMVector3Normalize(DirectX::XMVector3Cross(
				DirectX::XMVectorSubtract(p[1], p[0]), DirectX::XMVectorSubtract(p[2], p[0])));
			DirectX::PackedVector::XMUDECN4 packed;
			DirectX::PackedVector::XMStoreUDecN4(&packed, DirectX::XMVectorMultiplyAdd(n,
															  DirectX::XMVectorReplicate(0.5f), DirectX::XMVectorReplicate(0.5f)));
			triangle.normal = packed.v;
			return triangle;
		}

		/** @brief World bounds and glow of one placed object, which can hold several shapes. */
		struct PlacedObject
		{
			DirectX::BoundingBox bounds;
			bool glows = false;

			bool IsFixture() const
			{
				return IsLampFixture(2.0f * std::max({ bounds.Extents.x, bounds.Extents.y, bounds.Extents.z }), glows);
			}
		};

		PlacedObject Place(const DX12::Shape& shape, const DirectX::BoundingBox& bounds)
		{
			PlacedObject object;
			const DirectX::XMFLOAT3X4 transform(shape.transform.data());
			bounds.Transform(object.bounds, DirectX::XMLoadFloat3x4(&transform));
			object.glows = shape.illumination && std::ranges::any_of(shape.illumination->parts, &DX12::IlluminationPart::Glows);
			return object;
		}
	}

	void HitDirectory::Append(const DX12::IlluminationCapture* capture, uint32_t geometry, uint32_t offset, bool lamp)
	{
		const auto textureRow = [&](const std::string& path) {
			const auto [it, inserted] = indices.try_emplace(path, uint32_t(paths.size()));
			if (inserted)
				paths.push_back(it->first);
			return it->second;
		};
		HitInstance instance{ geometry, offset, uint32_t(parts.size()), 0 };
		bool hasResponse = false;
		if (capture) {
			for (const auto& source : capture->parts) {
				const auto textureHash = Util::ContentHash::HashString(source.path).low;
				const auto glowHash = Util::ContentHash::HashString(source.glowPath).low;
				const auto appearance = Util::ContentHash::HashBytes(&source.tint, sizeof(source.tint));
				const auto emission = Util::ContentHash::HashBytes(&source.emission, sizeof(source.emission));
				auto key = Util::ContentHash::CombineHashes(Util::ContentHash::CombineHashes(appearance, emission),
					{ textureHash ^ source.firstTriangle, glowHash ^ source.flags });
				if (!source.responsePath.empty()) {
					auto responseKey = Util::ContentHash::HashString(source.responsePath);
					responseKey.low ^= source.responseScales;
					key = Util::ContentHash::CombineHashes(key, responseKey);
				}
				instance.materialKey = std::rotl(instance.materialKey, 1) ^ uint32_t(key.high);
				const auto windowMask = globals::features::interiorSun.loaded ? InteriorSun::WindowMask(source.path) : std::string{};
				const bool window = !windowMask.empty();
				uint32_t texture = kHitNoResource, mask = kHitNoResource;
				if (window) {
					mask = textureRow(DX12::IlluminationMaskKey(windowMask));
					panes.resize(paths.size());
					panes[mask] = 1;
				}
				const auto glow = source.glowPath.empty() ? kHitNoResource : textureRow(source.glowPath);
				if (!source.path.empty()) {
					// Cutouts average visible color only. Grass and tree atlas paths already carry a region key.
					texture = source.alphaCutoff && !source.path.contains('|') ?
					              textureRow(DX12::IlluminationCropKey(source.path, 0, 0, 1, 1)) :
					              textureRow(source.path);
					panes.resize(paths.size());
					panes[texture] |= uint8_t(window || (source.flags & DX12::kIlluminationTranslucent));
				}
				const auto response = source.responsePath.empty() ? kHitNoResource : textureRow(DX12::IlluminationResponseKey(source.responsePath));
				hasResponse |= response != kHitNoResource;
				parts.push_back({ source.firstTriangle, texture, source.flags | (window ? DX12::kIlluminationWindow : 0u) | (lamp && source.Glows() ? DX12::kIlluminationGlowing : 0u), uint32_t(source.hasUV),
					source.tint, source.alphaCutoff, source.emission, glow, mask, response, source.responseScales });
				++instance.partCount;
			}
		}
		instance.materialKey = (instance.materialKey & ~kHitHasResponse) | (hasResponse ? kHitHasResponse : 0u);
		instances.push_back(instance);
		panes.resize(paths.size());
	}

	void HitDirectory::Upload(ID3D12Resource* buffer) const
	{
		Util::NativeUploadMapping mapping(buffer);
		const auto size = instances.size() * sizeof(HitInstance);
		if (size)
			mapping.Write(0, instances.data(), size);
		if (!parts.empty())
			mapping.Write(size, parts.data(), parts.size() * sizeof(HitPart));
	}

	std::shared_ptr<const IlluminationGeometry> IlluminationGeometry::Build(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
		const SceneInputs& inputs, const IlluminationGeometry* previous, std::vector<winrt::com_ptr<ID3D12Resource>>& staging)
	{
		ZoneScopedN("DX12::Illumination::StaticGeometry");
		auto result = std::make_shared<IlluminationGeometry>();
		HitDirectory records;
		records.instances.reserve(inputs.geometry.size());
		records.parts.reserve(inputs.geometry.size());
		std::vector<uint32_t> remap(previous ? previous->pages.size() : 0, kHitNoResource);
		std::vector<Triangle> triangles;
		const size_t stagingBase = staging.size();
		std::vector<uint32_t> copies;
		uint32_t page = kHitNoResource;
		size_t resident = 0;
		uint64_t budget = VideoMemoryBudget::Query(device, 0).effectiveBytes;
		std::vector<uint32_t> cutouts, opaque;
		cutouts.reserve(std::min(inputs.illuminationCutouts, inputs.geometry.size()));
		opaque.reserve(inputs.geometry.size());
		for (uint32_t i = 0; i < inputs.geometry.size(); ++i) {
			const auto& shape = *inputs.geometry[i];
			const auto* capture = shape.illumination.get();
			records.Append(capture, kHitNoResource, 0);
			if (shape.alphaBaked || !capture || !capture->HasCutout())
				opaque.push_back(i);
			else
				cutouts.push_back(i);
		}
		if (records.Bytes() > budget || records.Bytes() > UINT32_MAX)
			return {};
		budget -= records.Bytes();
		const auto flush = [&]() {
			if (triangles.empty())
				return;
			const auto bytes = triangles.size() * sizeof(Triangle);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
			auto upload = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, desc,
				D3D12_RESOURCE_STATE_GENERIC_READ, L"RaytracedIllumination::TriangleUpload");
			Util::WriteNativeUpload(upload.get(), triangles.data(), bytes);
			result->pages[page] = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, desc,
				D3D12_RESOURCE_STATE_COPY_DEST, L"RaytracedIllumination::StaticTriangles");
			staging.push_back(std::move(upload));
			copies.push_back(page);
			triangles.clear();
			page = kHitNoResource;
		};
		std::unordered_map<uint32_t, PlacedObject> objects;
		const auto pack = [&](uint32_t i) {
			const auto& shape = inputs.geometry[i];
			const auto* capture = shape->illumination.get();
			auto key = shape->mesh;
			if (capture && capture->uvKey)
				key = Util::ContentHash::CombineHashes(key, { uint64_t(shape->alphaBaked), capture->uvKey });
			const auto [entry, added] = result->meshes.try_emplace(key, Slice{ kHitNoResource, 0, {} });
			auto& slice = entry->second;
			if (added && !shape->positions.empty())
				DirectX::BoundingBox::CreateFromPoints(slice.bounds, shape->positions.size(), shape->positions.data(), sizeof(float3));
			if (added && previous) {
				const auto old = previous->meshes.find(key);
				if (old != previous->meshes.end() && old->second.page < remap.size()) {
					auto& next = remap[old->second.page];
					if (next == kHitNoResource && result->pages.size() < kStaticPages) {
						const auto& buffer = previous->pages[old->second.page];
						if (resident + buffer->GetDesc().Width <= kMaxGeometryBytes) {
							next = uint32_t(result->pages.size());
							result->pages.push_back(buffer);
							resident += buffer->GetDesc().Width;
						}
					}
					slice.page = next;
					slice.offset = old->second.offset;
				}
			}
			if (added && slice.page == kHitNoResource) {
				const size_t bytes = shape->indices.size() / 3 * sizeof(Triangle);
				if (bytes + triangles.size() * sizeof(Triangle) > kPageBytes)
					flush();
				if (bytes && bytes * 2 <= budget && resident + bytes <= kMaxGeometryBytes &&
					(page != kHitNoResource || result->pages.size() < kStaticPages)) {
					if (page == kHitNoResource) {
						page = uint32_t(result->pages.size());
						result->pages.emplace_back();
					}
					slice.page = page;
					slice.offset = uint32_t(triangles.size());
					for (size_t index = 0; index + 2 < shape->indices.size(); index += 3)
						triangles.push_back(PackTriangle(*shape, index));
					budget -= bytes * 2;
					resident += bytes;
				}
			}
			auto& record = records.instances[i];
			record.geometry = slice.page;
			record.offset = slice.offset;
			record.reference = shape->source.formID;
			const auto object = Place(*shape, slice.bounds);
			record.lampFixture = object.IsFixture();
			if (!record.reference)
				return;
			const auto [placed, first] = objects.try_emplace(record.reference, object);
			if (!first) {
				DirectX::BoundingBox::CreateMerged(placed->second.bounds, placed->second.bounds, object.bounds);
				placed->second.glows |= object.glows;
			}
		};
		// Visibility needs these UVs even when there is no budget left for opaque shading.
		for (auto i : cutouts)
			pack(i);
		flush();
		for (auto i : opaque)
			pack(i);
		flush();
		for (auto& record : records.instances)
			if (record.reference)
				record.lampFixture = objects.at(record.reference).IsFixture();
		result->directory = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, CD3DX12_RESOURCE_DESC::Buffer(records.Bytes()),
			D3D12_RESOURCE_STATE_GENERIC_READ, L"RaytracedIllumination::StaticInstances");
		records.Upload(result->directory.get());
		result->paths = std::move(records.paths);
		result->panes = std::move(records.panes);
		for (size_t i = 0; i < copies.size(); ++i)
			commands->CopyResource(result->pages[copies[i]].get(), staging[stagingBase + i].get());
		TracyPlot("DX12.Illumination.TriangleBytes", int64_t(resident));
		return result;
	}
}
