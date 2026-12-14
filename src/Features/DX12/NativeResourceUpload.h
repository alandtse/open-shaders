#pragma once

#include <cstddef>
#include <d3d12.h>
#include <winrt/base.h>

namespace Util
{
	// Allocation admission and fence retirement remain the caller's responsibility.
	winrt::com_ptr<ID3D12Resource> CreateNativeResource(ID3D12Device* device, D3D12_HEAP_TYPE heap,
		const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state, const wchar_t* name = nullptr);
	class NativeUploadMapping
	{
	public:
		explicit NativeUploadMapping(ID3D12Resource* resource);
		~NativeUploadMapping();
		NativeUploadMapping(const NativeUploadMapping&) = delete;
		NativeUploadMapping& operator=(const NativeUploadMapping&) = delete;
		void Write(size_t offset, const void* bytes, size_t count);

	private:
		ID3D12Resource* resource;
		std::byte* mapped = nullptr;
		size_t capacity = 0;
		D3D12_RANGE written{ 0, 0 };
	};
	void WriteNativeUpload(ID3D12Resource* resource, const void* bytes, size_t count);
}
