#include "NativeResourceUpload.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <stdexcept>

winrt::com_ptr<ID3D12Resource> Util::CreateNativeResource(ID3D12Device* device, D3D12_HEAP_TYPE heap,
	const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state, const wchar_t* name)
{
	const D3D12_HEAP_PROPERTIES properties{ heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
	winrt::com_ptr<ID3D12Resource> resource;
	DX::ThrowIfFailed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(resource.put())));
	if (name)
		resource->SetName(name);
	return resource;
}

bool Util::CaughtOutOfMemory()
{
	try {
		throw;
	} catch (const DX::com_exception& error) {
		return error.code() == E_OUTOFMEMORY;
	} catch (const std::bad_alloc&) {
		return true;
	} catch (...) {
		return false;
	}
}

Util::NativeUploadMapping::NativeUploadMapping(ID3D12Resource* target) : resource(target)
{
	if (!resource)
		throw std::invalid_argument("Invalid native upload resource");
	const auto desc = resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width > SIZE_MAX)
		throw std::out_of_range("Invalid native upload buffer");
	capacity = size_t(desc.Width);
	const D3D12_RANGE noRead{ 0, 0 };
	void* address = nullptr;
	DX::ThrowIfFailed(resource->Map(0, &noRead, &address));
	mapped = static_cast<std::byte*>(address);
}

Util::NativeUploadMapping::~NativeUploadMapping()
{
	resource->Unmap(0, &written);
}

void Util::NativeUploadMapping::Write(size_t offset, const void* bytes, size_t count)
{
	if (offset > capacity || count > capacity - offset)
		throw std::out_of_range("Native upload exceeds buffer capacity");
	if (!count)
		return;
	if (!bytes)
		throw std::invalid_argument("Invalid native upload source");
	std::memcpy(mapped + offset, bytes, count);
	written.Begin = written.End ? (std::min)(written.Begin, offset) : offset;
	written.End = (std::max)(written.End, offset + count);
}

void Util::WriteNativeUpload(ID3D12Resource* resource, const void* bytes, size_t count, size_t offset)
{
	if (!count) {
		if (!resource || resource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
			throw std::invalid_argument("Invalid native upload resource");
		return;
	}
	NativeUploadMapping mapping(resource);
	mapping.Write(offset, bytes, count);
}
