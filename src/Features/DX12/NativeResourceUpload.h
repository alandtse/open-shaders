#pragma once

#include <cstddef>
#include <d3d12.h>
#include <winrt/base.h>

namespace Util
{
	/** @brief Creates a named D3D12 resource; allocation admission and fence retirement remain with the caller. */
	winrt::com_ptr<ID3D12Resource> CreateNativeResource(ID3D12Device* device, D3D12_HEAP_TYPE heap,
		const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state, const wchar_t* name = nullptr);
	/** @brief Call inside a catch block: reports whether memory ran out, so the work can be tried again later. */
	[[nodiscard]] bool CaughtOutOfMemory();
	/** @brief Maps an upload resource for the lifetime of the object. */
	class NativeUploadMapping
	{
	public:
		/** @brief Maps the given upload resource. */
		explicit NativeUploadMapping(ID3D12Resource* resource);
		/** @brief Unmaps the resource when the mapping ends. */
		~NativeUploadMapping();
		/** @brief Disables copying a mapping. */
		NativeUploadMapping(const NativeUploadMapping&) = delete;
		/** @brief Disables assigning a mapping. */
		NativeUploadMapping& operator=(const NativeUploadMapping&) = delete;
		/** @brief Writes bytes at an offset inside the mapping. */
		void Write(size_t offset, const void* bytes, size_t count);

	private:
		ID3D12Resource* resource;
		std::byte* mapped = nullptr;
		size_t capacity = 0;
		D3D12_RANGE written{ 0, 0 };
	};
	/** @brief Writes bytes to an upload resource at a byte offset through a temporary mapping. */
	void WriteNativeUpload(ID3D12Resource* resource, const void* bytes, size_t count, size_t offset = 0);
}
