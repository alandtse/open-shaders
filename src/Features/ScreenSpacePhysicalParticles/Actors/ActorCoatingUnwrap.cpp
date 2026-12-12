#include "ActorCoatings.h"
#include "Deferred.h"
#include "Globals.h"
#include "GpuPass.h"
#include "Profiler.h"
#include "Utils/D3D.h"
#include <BS_thread_pool.hpp>
#include <DirectXPackedVector.h>
#include <algorithm>
#include <cstring>

namespace ScreenSpacePhysicalParticles
{
	void ActorCoatings::PrepareDraw(ID3D11DeviceContext* context, UINT count, UINT start, INT base)
	{
		if (context != globals::d3d::context || !coatingSRV || !drawGeometry || !globals::deferred->deferredPass)
			return;
		const auto found = surfaceSlots.find(drawGeometry);
		if (found == surfaceSlots.end())
			return;
		auto& mesh = meshes[surfaces[found->second].mesh];
		winrt::com_ptr<ID3D11Buffer> indices, vertices;
		DXGI_FORMAT format{};
		UINT offset{}, vertexOffset{}, stride{};
		context->IAGetIndexBuffer(indices.put(), &format, &offset);
		context->IAGetVertexBuffers(0, 1, vertices.put(), &stride, &vertexOffset);
		auto range = std::ranges::find_if(mesh.draws, [&](const DrawRange& d) {
			return d.indices == indices && d.offset == offset && d.count == count && d.start == start && d.base == base && d.stride == stride && d.vertexOffset == vertexOffset;
		});
		if (range == mesh.draws.end() && captureOpen && !queuedUnwrapReadback && indices && vertices && count && count % 3 == 0 &&
			(format == DXGI_FORMAT_R16_UINT || format == DXGI_FORMAT_R32_UINT)) {
			D3D11_PRIMITIVE_TOPOLOGY topology;
			context->IAGetPrimitiveTopology(&topology);
			D3D11_BUFFER_DESC vd{}, id{};
			vertices->GetDesc(&vd);
			indices->GetDesc(&id);
			const UINT indexBytes = format == DXGI_FORMAT_R16_UINT ? 2 : 4;
			const uint64_t first = uint64_t(offset) + uint64_t(start) * indexBytes, bytes = uint64_t(count) * indexBytes;
			auto desc = drawGeometry->GetGeometryRuntimeData().vertexDesc;
			UINT positionBytes = stride;
			for (UINT attribute = 1; attribute < RE::BSGraphics::Vertex::VA_COUNT; ++attribute)
				if (desc.HasFlag(static_cast<RE::BSGraphics::Vertex::Flags>(1U << attribute))) {
					const auto attributeOffset = desc.GetAttributeOffset(static_cast<RE::BSGraphics::Vertex::Attribute>(attribute));
					if (attributeOffset)
						positionBytes = std::min(positionBytes, attributeOffset);
				}
			if (topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST && (positionBytes == 8 || positionBytes == 16) &&
				first + bytes <= id.ByteWidth && vd.ByteWidth <= 64 * 1024 * 1024 && bytes <= 16 * 1024 * 1024) {
				DrawRange draw;
				draw.indices = indices;
				draw.offset = offset;
				draw.count = count;
				draw.start = start;
				draw.stride = stride;
				draw.base = base;
				draw.vertexOffset = vertexOffset;
				draw.positionBytes = positionBytes;
				draw.uvOffset = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
				draw.indexFormat = format;
				D3D11_BUFFER_DESC staging{};
				staging.ByteWidth = vd.ByteWidth;
				staging.Usage = D3D11_USAGE_STAGING;
				staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				if (SUCCEEDED(globals::d3d::device->CreateBuffer(&staging, nullptr, draw.vertexReadback.put()))) {
					Util::SetResourceName(draw.vertexReadback.get(), "SSPP::CoatingVertexReadback");
					staging.ByteWidth = static_cast<UINT>(bytes);
					if (SUCCEEDED(globals::d3d::device->CreateBuffer(&staging, nullptr, draw.indexReadback.put()))) {
						Util::SetResourceName(draw.indexReadback.get(), "SSPP::CoatingIndexReadback");
						context->CopyResource(draw.vertexReadback.get(), vertices.get());
						D3D11_BOX box{ static_cast<UINT>(first), 0, 0, static_cast<UINT>(first + bytes), 1, 1 };
						context->CopySubresourceRegion(draw.indexReadback.get(), 0, 0, 0, 0, indices.get(), 0, &box);
						for (auto& old : mesh.draws) old.coordinates = nullptr;
						mesh.draws.push_back(std::move(draw));
						++drawRangeDiscoveries;
						range = std::prev(mesh.draws.end());
						queuedUnwrapReadback = true;
						meshWorkPending = true;
						for (UINT i = 0; i < kLookups; ++i)
							if (std::ranges::find(lookups[i].key.meshes, surfaces[found->second].mesh) != lookups[i].key.meshes.end())
								ClearLookup(i);
					}
				}
			}
		}
		auto* coordinates = range != mesh.draws.end() ? range->coordinates.get() : nullptr;
		if (!coordinates || drawMaterial.slot != found->second) {
			if (std::exchange(drawDataEnabled, false)) {
				WriteDrawData(drawMaterial, {});
				globals::state->UpdatePermutationBuffer();
			}
			return;
		}
		context->PSSetShaderResources(kCoordinatesSlot, 1, &coordinates);
		auto* bindPositions = range->bindPositions.get();
		context->VSSetShaderResources(kBindPositionsSlot, 1, &bindPositions);
		auto parameters = drawMaterial;
		parameters.enabled = 1;
		WriteDrawData(parameters, { mesh.uniqueGeometry ? 2U : 1U, range->firstVertex, 0, 0 });
		globals::state->UpdatePermutationBuffer();
		drawDataEnabled = true;
	}

	void ActorCoatings::FinishUnwraps()
	{
		if (!std::exchange(meshWorkPending, false))
			return;
		CS_GPU_PASS("SSPP::CoatingMeshPreparation");
		static BS::thread_pool<> worker(1);
		auto* context = globals::d3d::context;
		for (auto& mesh : meshes) {
			if (!mesh.references || mesh.draws.empty())
				continue;
			for (auto& draw : mesh.draws) {
				if (!draw.vertexReadback || draw.failed)
					continue;
				D3D11_MAPPED_SUBRESOURCE vertexData{}, indexData{};
				if (FAILED(context->Map(draw.vertexReadback.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &vertexData))) {
					meshWorkPending = true;
					continue;
				}
				if (FAILED(context->Map(draw.indexReadback.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &indexData))) {
					context->Unmap(draw.vertexReadback.get(), 0);
					meshWorkPending = true;
					continue;
				}
				D3D11_BUFFER_DESC desc{};
				draw.vertexReadback->GetDesc(&desc);
				std::unordered_map<uint32_t, uint32_t> remap;
				std::vector<uint32_t> materialUV;
				auto& source = draw.source;
				source.indices.reserve(draw.count);
				for (UINT n = 0; n < draw.count; ++n) {
					const auto index = draw.indexFormat == DXGI_FORMAT_R16_UINT ? static_cast<const uint16_t*>(indexData.pData)[n] : static_cast<const uint32_t*>(indexData.pData)[n];
					const int64_t address = int64_t(draw.vertexOffset) + (int64_t(index) + draw.base) * draw.stride;
					if (address < 0 || uint64_t(address) + std::max(draw.positionBytes, draw.uvOffset + 4) > desc.ByteWidth) {
						draw.failed = true;
						break;
					}
					auto [entry, inserted] = remap.try_emplace(index, static_cast<uint32_t>(source.positions.size()));
					if (inserted) {
						std::array<float, 3> position;
						const auto* data = static_cast<const std::byte*>(vertexData.pData) + address;
						if (draw.positionBytes == 16)
							std::memcpy(position.data(), data, sizeof(position));
						else {
							uint16_t half[3];
							std::memcpy(half, data, sizeof(half));
							for (UINT k = 0; k < 3; ++k) position[k] = DirectX::PackedVector::XMConvertHalfToFloat(half[k]);
						}
						source.positions.push_back(position);
						uint32_t uv{};
						std::memcpy(&uv, data + draw.uvOffset, sizeof(uv));
						materialUV.push_back(uv);
					}
					source.indices.push_back(entry->second);
				}
				context->Unmap(draw.indexReadback.get(), 0);
				context->Unmap(draw.vertexReadback.get(), 0);
				draw.indexReadback = nullptr;
				draw.vertexReadback = nullptr;
				if (!draw.failed) {
					uint32_t first = UINT32_MAX, last = 0;
					for (const auto& [index, unused] : remap) {
						first = std::min(first, index);
						last = std::max(last, index);
					}
					draw.preparationVertices.resize(last - first + 1);
					for (const auto& [index, vertex] : remap) {
						auto& output = draw.preparationVertices[index - first];
						std::memcpy(&output, source.positions[vertex].data(), 12);
						std::memcpy(&output.w, &materialUV[vertex], 4);
					}
					draw.firstVertex = first;
					draw.bindVertexCount = static_cast<UINT>(draw.preparationVertices.size());
					if (mesh.uniqueGeometry)
						PrepareVertices(draw);
				}
			}
			if (mesh.unwrap.valid()) {
				if (mesh.unwrap.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
					meshWorkPending = true;
					continue;
				}
				const auto& [result, unitsPerUV] = mesh.unwrap.get();
				if (mesh.unwrapDrawCount == mesh.draws.size()) {
					if (result.size() != mesh.draws.size()) {
						for (auto& draw : mesh.draws) draw.failed = true;
						logger::warn("SSPP: could not generate coating UVs for mesh {}", &mesh - meshes.data());
					} else {
						mesh.unitsPerUV = float2{ unitsPerUV[0], unitsPerUV[1] };
						for (size_t i = 0; i < result.size(); ++i) {
							D3D11_BUFFER_DESC desc{};
							desc.ByteWidth = static_cast<UINT>(result[i].size() * sizeof(CoatingUnwrap::Triangle));
							desc.Usage = D3D11_USAGE_IMMUTABLE;
							desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
							desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
							desc.StructureByteStride = sizeof(CoatingUnwrap::Triangle);
							D3D11_SUBRESOURCE_DATA initial{ result[i].data(), 0, 0 };
							winrt::com_ptr<ID3D11Buffer> buffer;
							DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, &initial, buffer.put()));
							Util::SetResourceName(buffer.get(), "SSPP::CoatingUVTriangles");
							DX::ThrowIfFailed(globals::d3d::device->CreateShaderResourceView(buffer.get(), nullptr, mesh.draws[i].coordinates.put()));
							Util::SetResourceName(mesh.draws[i].coordinates.get(), "SSPP::CoatingUVTriangles SRV");
						}
						for (UINT lookupIndex = 0; lookupIndex < kLookups; ++lookupIndex)
							if (std::ranges::find(lookups[lookupIndex].key.meshes, static_cast<UINT>(&mesh - meshes.data())) != lookups[lookupIndex].key.meshes.end())
								ClearLookup(lookupIndex);
						for (UINT slot = 0; slot < kSurfaces; ++slot)
							if (surfaces[slot].geometry && surfaces[slot].mesh == static_cast<UINT>(&mesh - meshes.data()))
								ClearSurface(slot);
					}
				}
				mesh.unwrap = {};
			}
			if (std::ranges::any_of(mesh.draws, [](const DrawRange& d) { return d.vertexReadback || d.failed || d.coordinates; }))
				continue;
			std::vector<CoatingUnwrap::Mesh> input;
			for (const auto& draw : mesh.draws) input.push_back(draw.source);
			mesh.unwrapDrawCount = input.size();
			meshWorkPending = true;
			mesh.unwrap = worker.submit_task([input = std::move(input)] {
									try {
										std::array<float, 2> units{};
										auto result = CoatingUnwrap::Generate(input, &units);
										return std::pair{ std::move(result), units };
									} catch (const std::exception& error) {
										logger::warn("SSPP: coating unwrap failed: {}", error.what());
										return std::pair{ CoatingUnwrap::Result{}, std::array<float, 2>{} };
									}
								})
			                  .share();
		}
		for (auto& mesh : meshes) {
			if (mesh.uniqueGeometry || !std::ranges::any_of(mesh.draws, [](const DrawRange& draw) { return bool(draw.bindPositions); }))
				continue;
			if (std::ranges::any_of(lookups, [&](const Lookup& entry) { return entry.used && !entry.ready && std::ranges::find(entry.key.meshes, static_cast<UINT>(&mesh - meshes.data())) != entry.key.meshes.end(); }))
				meshWorkPending = true;
			else
				for (auto& draw : mesh.draws) draw.bindPositions = nullptr;
		}
		uint64_t bytes = 0;
		for (const auto& mesh : meshes)
			for (const auto& draw : mesh.draws) {
				if (draw.coordinates)
					bytes += uint64_t(draw.count / 3) * sizeof(CoatingUnwrap::Triangle);
				if (draw.bindPositions)
					bytes += uint64_t(draw.bindVertexCount) * 16;
			}
		generatedUVBytes = bytes;
	}
	void ActorCoatings::PrepareVertices(DrawRange& draw)
	{
		if (draw.bindPositions || draw.preparationVertices.empty())
			return;
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = draw.bindVertexCount * sizeof(float4);
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = sizeof(float4);
		D3D11_SUBRESOURCE_DATA initial{ draw.preparationVertices.data(), 0, 0 };
		winrt::com_ptr<ID3D11Buffer> buffer;
		DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, &initial, buffer.put()));
		Util::SetResourceName(buffer.get(), "SSPP::CoatingBindPositions");
		DX::ThrowIfFailed(globals::d3d::device->CreateShaderResourceView(buffer.get(), nullptr, draw.bindPositions.put()));
		Util::SetResourceName(draw.bindPositions.get(), "SSPP::CoatingBindPositions SRV");
		meshWorkPending = true;
	}

}
