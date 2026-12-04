#pragma once

#include "NativeShadowMaterial.h"
#include "Utils/D3D.h"
#include <directx/d3dx12.h>
#include <cstring>
#include <stdexcept>

namespace DX12Native::ReceiverGeometry
{
	struct GpuTable
	{
		std::array<winrt::com_ptr<ID3D12Resource>, 5> resources;
		std::array<uint32_t, 5> counts{};
		static constexpr std::array<uint32_t, 5> strides{ sizeof(Record), 12, 12, 4, 4 };
		uint64_t bytes = 0;
		void Bind(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE cpu, UINT step) const
		{
			for (size_t i = 0; i < resources.size(); ++i) {
				D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
				desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				desc.Buffer.NumElements = std::max(counts[i], 1u);
				desc.Buffer.StructureByteStride = strides[i];
				device->CreateShaderResourceView(resources[i].get(), &desc, cpu);
				cpu.ptr += step;
			}
		}

		// Static publications live in local GPU memory and hold their upload
		// staging until the existing acceleration producer fence retires.
		static GpuTable Create(ID3D12Device* device, const Table& table,
			ID3D12GraphicsCommandList* commands = nullptr, std::vector<winrt::com_ptr<ID3D12Resource>>* staging = nullptr)
		{
			GpuTable result;
			const auto upload = [&](size_t i, const auto& values) {
				const uint64_t bytes = uint64_t(std::max<size_t>(1, values.size())) * strides[i];
				if (values.size() > UINT32_MAX)
					throw std::runtime_error("Native receiver metadata count overflow");
				result.counts[i] = uint32_t(values.size());
				const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
				const auto uploadHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
				winrt::com_ptr<ID3D12Resource> source;
				DX::ThrowIfFailed(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(source.put())));
				void* mapped = nullptr;
				const D3D12_RANGE noRead{};
				DX::ThrowIfFailed(source->Map(0, &noRead, &mapped));
				if (values.empty())
					std::memset(mapped, 0, size_t(bytes));
				else
					std::memcpy(mapped, values.data(), size_t(bytes));
				source->Unmap(0, nullptr);
				result.bytes += device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				if (!commands || !staging) {
					result.resources[i] = std::move(source);
					return;
				}
				const auto local = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
				DX::ThrowIfFailed(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(result.resources[i].put())));
				commands->CopyBufferRegion(result.resources[i].get(), 0, source.get(), 0, bytes);
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(result.resources[i].get(),
					D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				commands->ResourceBarrier(1, &barrier);
				staging->push_back(std::move(source));
			};
			upload(0, table.records);
			upload(1, table.positions);
			upload(2, table.attributes);
			upload(3, table.indices);
			upload(4, table.alphaWords);
			return result;
		}
	};

	template <class Position>
	bool AppendSurface(Table& table, uint64_t identity, const std::vector<Position>& positions,
		std::span<const uint32_t> indices, const Surface* surface, bool receiver = true, bool caster = true)
	{
		Material opaque;
		opaque.kind = MaterialKind::Opaque;
		const auto& material = surface ? surface->material : opaque;
		const auto room = surface ? surface->roomIdentity : 0ull;
		std::vector<Vertex> vertices;
		vertices.reserve(positions.size());
		if (material.kind == MaterialKind::AlphaTest && (!surface || !surface->opacity || surface->attributes.size() != positions.size()))
			return false;
		for (size_t i = 0; i < positions.size(); ++i) {
			Vertex v;
			if constexpr (requires { positions[i].x; })
				v.position = { positions[i].x, positions[i].y, positions[i].z };
			else
				v.position = positions[i];
			if (material.kind == MaterialKind::AlphaTest) {
				const auto& a = surface->attributes[i];
				v.uv = { a[0], a[1] };
				v.alpha = a[2];
			}
			vertices.push_back(v);
		}
		if (!table.Append(identity, uint32_t(room), vertices, indices, material,
			surface && surface->opacity ? surface->opacity->View() : AlphaImage{}, receiver, caster,
			surface ? reinterpret_cast<uintptr_t>(surface->opacity.get()) : 0))
			return false;
		table.records.back().roomHigh = uint32_t(room >> 32);
		return true;
	}
}
