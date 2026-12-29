#pragma once
#include "HeapPageCursor.h"
#include "VideoMemoryBudget.h"

#include <directx/d3dx12.h>
#include <stdexcept>

namespace DX12Native
{
	/** @brief Places small buffers in shared heaps, because a committed allocation for each one stalls the render thread. */
	class NativeBufferPool
	{
	public:
		/** @brief Selects the heap type and debug name shared by every page. */
		NativeBufferPool(D3D12_HEAP_TYPE type, const wchar_t* name) :
			heapType(type), heapName(name) {}

		/** @brief Creates a buffer that keeps its page alive; throws when creation fails or video memory runs short. */
		winrt::com_ptr<ID3D12Resource> Create(ID3D12Device* device, uint64_t bytes, D3D12_RESOURCE_STATES state,
			D3D12_RESOURCE_FLAGS flags, const wchar_t* name)
		{
			auto place = cursor.Place(bytes);
			winrt::com_ptr<ID3D12Heap> heap = page;
			if (place.newPageBytes) {
				if (heapType == D3D12_HEAP_TYPE_DEFAULT && place.newPageBytes > VideoMemoryBudget::Query(device, 0).effectiveBytes)
					throw std::runtime_error("Pooled buffer page exceeds DXGI allowance");
				const CD3DX12_HEAP_DESC desc(place.newPageBytes, heapType, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS);
				heap = nullptr;
				DX::ThrowIfFailed(device->CreateHeap(&desc, IID_PPV_ARGS(heap.put())));
				heap->SetName(heapName);
			}
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, flags);
			winrt::com_ptr<ID3D12Resource> buffer;
			DX::ThrowIfFailed(device->CreatePlacedResource(heap.get(), place.offset, &desc, state, nullptr, IID_PPV_ARGS(buffer.put())));
			DX::ThrowIfFailed(buffer->SetPrivateDataInterface(kPageOwner, heap.get()));
			buffer->SetName(name);
			if (cursor.Commit(place))
				page = std::move(heap);
			return buffer;
		}

	private:
		static constexpr GUID kPageOwner{ 0x6b0f3a52, 0x9d1e, 0x4c77, { 0xa3, 0x58, 0x1f, 0x42, 0xc6, 0x0b, 0x7e, 0x91 } };

		D3D12_HEAP_TYPE heapType;
		const wchar_t* heapName;
		HeapPageCursor cursor;
		winrt::com_ptr<ID3D12Heap> page;
	};
}
