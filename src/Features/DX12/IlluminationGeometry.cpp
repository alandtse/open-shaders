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
#include <cstring>
#include <limits>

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

		uint32_t PackTangent(const DirectX::XMVECTOR (&p)[3], const Triangle& triangle)
		{
			using namespace DirectX;
			using namespace DirectX::PackedVector;
			const auto uv = [&](uint32_t i) {
				const auto pair = triangle.uv[i];
				return float2{ XMConvertHalfToFloat(uint16_t(pair)), XMConvertHalfToFloat(uint16_t(pair >> 16)) };
			};
			const auto a = uv(0), b = uv(1), c = uv(2);
			const float det = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
			if (!(std::abs(det) > std::numeric_limits<float>::epsilon()))
				return 0;
			const auto tangent = XMVectorSubtract(XMVectorScale(XMVectorSubtract(p[1], p[0]), c.y - a.y),
				XMVectorScale(XMVectorSubtract(p[2], p[0]), b.y - a.y));
			if (!(XMVectorGetX(XMVector3LengthSq(tangent)) > std::numeric_limits<float>::min()))
				return 0;
			XMUDECN4 packed;
			XMStoreUDecN4(&packed, XMVectorMultiplyAdd(XMVector3Normalize(tangent),
				XMVectorReplicate(std::copysign(0.5f, det)), XMVectorReplicate(0.5f)));
			return (packed.v & 0x3fffffffu) | ((det > 0 ? 1u : 2u) << 30);
		}

		uint32_t AttributeFlags(const DX12::IlluminationCapture* capture)
		{
			if (!capture)
				return 0;
			const bool terrain = std::ranges::any_of(capture->parts, [](const auto& part) { return bool(part.layers); });
			const bool normal = terrain || std::ranges::any_of(capture->parts, [](const auto& part) {
				return part.physical && (!part.physical->normalPath.empty() || !part.physical->heightPath.empty());
			});
			const uint32_t color = capture->vertexData.empty() ? 0u : (terrain ? kHitHasWeights : kHitHasColor);
			return color | (normal && !capture->packedUVs.empty() ? kHitHasTangent : 0u);
		}

		Triangle PackTriangle(const DX12::Shape& shape, size_t index, uint32_t flags, std::byte* attributes)
		{
			Triangle triangle{};
			DirectX::XMVECTOR p[3];
			auto* color = attributes + ((flags & kHitHasTangent) ? sizeof(uint32_t) : 0);
			for (size_t j = 0; j < 3; ++j) {
				const auto vertex = shape.indices[index + j];
				if (vertex >= shape.positions.size())
					return {};
				const auto& v = shape.positions[vertex];
				p[j] = DirectX::XMVectorSet(v.x, v.y, v.z, 0);
				const auto uv = shape.alphaBaked ? index + j : vertex;
				if (shape.illumination && uv < shape.illumination->packedUVs.size())
					triangle.uv[j] = shape.illumination->packedUVs[uv];
				if (flags & (kHitHasColor | kHitHasWeights)) {
					const auto& stream = shape.illumination->vertexData;
					const auto value = uv < stream.size() ? stream[uv] :
					                   DX12::IlluminationVertex{ flags & kHitHasWeights ? UINT8_MAX : UINT32_MAX, 0 };
					const auto bytes = flags & kHitHasWeights ? sizeof(value) : sizeof(value.front());
					std::memcpy(color, value.data(), bytes);
					color += bytes;
				}
			}
			const auto n = DirectX::XMVector3Normalize(DirectX::XMVector3Cross(
				DirectX::XMVectorSubtract(p[1], p[0]), DirectX::XMVectorSubtract(p[2], p[0])));
			DirectX::PackedVector::XMUDECN4 packed;
			DirectX::PackedVector::XMStoreUDecN4(&packed, DirectX::XMVectorMultiplyAdd(n,
															  DirectX::XMVectorReplicate(0.5f), DirectX::XMVectorReplicate(0.5f)));
			triangle.normal = packed.v;
			if (flags & kHitHasTangent) {
				const auto tangent = PackTangent(p, triangle);
				std::memcpy(attributes, &tangent, sizeof(tangent));
			}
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
		HitInstance instance{ geometry, offset, uint32_t(parts.size()), 0 };
		auto& range = coverage.ranges.emplace_back();
		range.first = uint32_t(coverage.textures.size());
		bool hasResponse = false, hasThinSheet = false;
		const auto textureRow = [&](const std::string& path, bool visible) {
			if (path.empty())
				return kHitNoResource;
			const auto [it, inserted] = indices.try_emplace(path, uint32_t(paths.size()));
			if (inserted) {
				paths.push_back(it->first);
				panes.push_back(0);
			}
			if (visible)
				coverage.textures.push_back(it->second);
			return it->second;
		};
		const auto pack = [&](const DX12::IlluminationPart& source, bool layer) {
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
			const auto windowMask = !layer && globals::features::interiorSun.loaded ? InteriorSun::WindowMask(source.path) : std::string{};
			const bool window = !windowMask.empty();
			uint32_t texture = kHitNoResource, mask = kHitNoResource;
			if (window) {
				mask = textureRow(DX12::IlluminationMaskKey(windowMask), false);
				panes[mask] = 1;
			}
			const bool legacy = source.physical && (source.physical->params.flags & (kPhysicalParallax | kPhysicalComplex));
			if (legacy)
				key = Util::ContentHash::CombineHashes(key, { source.responseScales, source.physical->params.flags });
			const bool authored = legacy || (source.physical && (source.physical->params.flags & (kPhysicalMarked | kPhysicalProjected)));
			const bool visible = authored || !source.responsePath.empty() || layer || source.Glows();
			const auto response = source.responsePath.empty() ? kHitNoResource : textureRow(DX12::IlluminationResponseKey(source.responsePath), true);
			const auto glow = textureRow(DX12::IlluminationMapKey(source.glowPath, DX12::IlluminationCrop::kGlowSuffix), true);
			if (!source.path.empty()) {
				texture = source.alphaCutoff && !source.path.contains('|') ?
				              textureRow(DX12::IlluminationCropKey(source.path, 0, 0, 1, 1), visible) :
				              textureRow(source.path, visible);
				if (texture != kHitNoResource)
					panes[texture] |= uint8_t(window || (source.flags & DX12::kIlluminationTranslucent));
			}
			hasResponse |= authored || !source.responsePath.empty();
			HitPart part{ source.firstTriangle, texture, source.flags | (window ? DX12::kIlluminationWindow : 0u) |
					(lamp && source.Glows() ? DX12::kIlluminationGlowing : 0u), uint32_t(source.hasUV || layer),
				source.tint, source.alphaCutoff, source.emission, glow, mask, response, source.responseScales,
				kHitNoResource, kHitNoResource, 0 };
			if (source.physical)
				part.addressFlags = source.physical->params.flags & (kPhysicalClampU | kPhysicalClampV);
			if (!layer && !window)
				part.flags |= source.DirectOwner(response != kHitNoResource);
			if (authored) {
				const auto& surface = source.physical;
				hasThinSheet |= !layer && source.ThinSheet();
				const auto auxiliary = [&](const std::string& path, std::string_view suffix) {
					if (path.empty())
						return kHitNoResource;
					key = Util::ContentHash::CombineHashes(key, Util::ContentHash::HashString(path));
					return textureRow(DX12::IlluminationMapKey(path, suffix), true);
				};
				key = Util::ContentHash::CombineHashes(key, Util::ContentHash::HashBytes(&surface->params, sizeof(surface->params)));
				part.physicalOffset = uint32_t(physical.size());
				physical.push_back({ surface->params,
					auxiliary(surface->normalPath, DX12::IlluminationCrop::kNormalSuffix),
					auxiliary(surface->heightPath, DX12::IlluminationCrop::kHeightSuffix),
					auxiliary(surface->featurePath, DX12::IlluminationCrop::kFeatureSuffix),
					auxiliary(surface->feature2Path, DX12::IlluminationCrop::kFeatureSuffix) });
			}
			instance.materialKey = std::rotl(instance.materialKey, 1) ^ uint32_t(key.high);
			return part;
		};
		if (capture) {
			instance.partCount = uint32_t(capture->parts.size());
			instance.materialKey = uint32_t(capture->uvKey);
			parts.resize(parts.size() + instance.partCount);
			size_t cursor = instance.firstPart;
			for (const auto& source : capture->parts) {
				auto part = pack(source, false);
				if (source.layers) {
					part.firstLayer = uint32_t(parts.size());
					for (const auto& layer : *source.layers)
						parts.push_back(pack(layer, true));
				}
				parts[cursor++] = part;
			}
		}
		range.count = uint32_t(coverage.textures.size()) - range.first;
		coverage.hasThinSheet |= hasThinSheet;
		instance.materialKey = (instance.materialKey & ~(kHitHasResponse | kHitHasThinSheet)) |
		                       (hasResponse ? kHitHasResponse : 0u) | (hasThinSheet ? kHitHasThinSheet : 0u);
		instances.push_back(instance);
	}

	void HitDirectory::Upload(ID3D12Resource* buffer)
	{
		Util::NativeUploadMapping mapping(buffer);
		const auto size = instances.size() * sizeof(HitInstance);
		const auto physicalStart = size + parts.size() * sizeof(HitPart);
		for (auto& part : parts) {
			if (part.firstLayer != kHitNoResource)
				part.firstLayer = uint32_t(size + part.firstLayer * sizeof(HitPart));
			if (part.physicalOffset != kHitNoResource)
				part.physicalOffset = uint32_t(physicalStart + part.physicalOffset * sizeof(HitPhysical));
		}
		if (size)
			mapping.Write(0, instances.data(), size);
		if (!parts.empty())
			mapping.Write(size, parts.data(), parts.size() * sizeof(HitPart));
		if (!physical.empty())
			mapping.Write(physicalStart, physical.data(), physical.size() * sizeof(HitPhysical));
	}

	std::shared_ptr<const IlluminationGeometry> IlluminationGeometry::Build(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
		const SceneInputs& inputs, const IlluminationGeometry* previous, std::vector<winrt::com_ptr<ID3D12Resource>>& staging)
	{
		ZoneScopedN("DX12::Illumination::StaticGeometry");
		auto result = std::make_shared<IlluminationGeometry>();
		HitDirectory records;
		records.instances.reserve(inputs.geometry.size());
		records.parts.reserve(inputs.geometry.size());
		records.coverage.ranges.reserve(inputs.geometry.size());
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
			const auto flags = AttributeFlags(capture);
			if (capture && (capture->uvKey || flags))
				key = Util::ContentHash::CombineHashes(key, { uint64_t(shape->alphaBaked) | (uint64_t(flags) << 1), capture->uvKey });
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
					slice.attributes = old->second.attributes;
					slice.attributeFlags = old->second.attributeFlags;
				}
			}
			if (added && slice.page == kHitNoResource) {
				const size_t count = shape->indices.size() / 3;
				size_t stride = HitAttributeStride(flags);
				const auto padded = (count * stride + sizeof(Triangle) - 1) / sizeof(Triangle);
				size_t bytes = (count + padded) * sizeof(Triangle);
				if (bytes * 2 > budget || resident + bytes > kMaxGeometryBytes) {
					bytes = count * sizeof(Triangle);
					stride = 0;
				}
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
					slice.attributes = uint32_t((slice.offset + count) * sizeof(Triangle));
					slice.attributeFlags = stride ? flags : 0;
					triangles.resize(triangles.size() + bytes / sizeof(Triangle));
					auto* attributes = reinterpret_cast<std::byte*>(triangles.data()) + slice.attributes;
					for (size_t index = 0; index < count; ++index)
						triangles[slice.offset + index] = PackTriangle(*shape, index * 3, slice.attributeFlags, attributes + index * stride);
					budget -= bytes * 2;
					resident += bytes;
				}
			}
			auto& record = records.instances[i];
			record.geometry = slice.page;
			record.offset = slice.offset;
			record.attributes = slice.attributes;
			record.attributeFlags = slice.attributeFlags;
			record.reference = shape->source.formID;
			const auto object = Place(*shape, slice.bounds);
			records.coverage.ranges[i].bounds = object.bounds;
			if (record.geometry == kHitNoResource)
				records.coverage.ranges[i].count = 0;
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
		std::erase_if(records.coverage.ranges, [](const auto& range) { return !range.count; });
		result->coverage = std::move(records.coverage);
		for (size_t i = 0; i < copies.size(); ++i)
			commands->CopyResource(result->pages[copies[i]].get(), staging[stagingBase + i].get());
		TracyPlot("DX12.Illumination.TriangleBytes", int64_t(resident));
		return result;
	}
}
