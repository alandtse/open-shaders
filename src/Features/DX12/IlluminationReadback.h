#pragma once

#include "IlluminationCoverage.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

namespace DX12Native
{
	/** @brief Preserve completed meshes even when logging the interrupted batch runs out of memory. */
	inline void ReportDecodeFailure(const char* source) noexcept
	{
		static Util::OnceFlag reported;
		if (reported.First()) {
			try {
				logger::warn("DX12 {} geometry decode interrupted, retrying missing meshes on the next scan", source);
			} catch (...) {}
		}
	}

	/** @brief Gather missing geometry streams into one nonblocking staging buffer per batch. */
	class IlluminationReadback
	{
	public:
		/** @brief Limit outstanding GPU regions while accepting CPU-backed streams directly. */
		explicit IlluminationReadback(size_t limit) : maxCopies(limit) {}

		/** @brief Number of queued copy regions, also a rollback point for the current mesh. */
		[[nodiscard]] size_t Size() const { return copies.size(); }

		/** @brief Discard a rejected mesh before its destination storage is freed. */
		void Rollback(size_t checkpoint) { copies.resize(checkpoint); }

		/** @brief Snapshot a validated CPU range or queue a GPU copy into batch-owned storage. */
		[[nodiscard]] bool Snapshot(ID3D11Buffer* buffer, const void* data, void* destination, size_t bytes, size_t first = 0)
		{
			if (!destination || !ValidReadbackRange(first, bytes, UINT32_MAX))
				return false;
			if (data) {
				std::memcpy(destination, static_cast<const uint8_t*>(data) + first, bytes);
				return true;
			}
			if (!buffer || copies.size() >= maxCopies)
				return false;
			D3D11_BUFFER_DESC original{};
			buffer->GetDesc(&original);
			if (!ValidReadbackRange(first, bytes, original.ByteWidth))
				return false;
			auto& copy = copies.emplace_back();
			copy.buffer.copy_from(buffer);
			copy.destination = destination;
			copy.first = UINT(first);
			copy.bytes = UINT(bytes);
			return true;
		}

		/** @brief Submit the batch on the immediate context while the source buffers are still retained. */
		[[nodiscard]] bool Stage(ID3D11Device* device, ID3D11DeviceContext* context, const char* name, IlluminationReadback* previous = nullptr)
		{
			if (copies.empty())
				return true;
			D3D11_BUFFER_DESC desc{};
			for (const auto& copy : copies) {
				if (!ValidReadbackRange(desc.ByteWidth, copy.bytes, UINT32_MAX))
					return false;
				desc.ByteWidth += copy.bytes;
			}
			copyIndex = 0;
			sourceOffset = copied = capacity = 0;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (previous && previous->recycled && previous->capacity >= desc.ByteWidth) {
				staging = std::move(previous->recycled);
				capacity = previous->capacity;
			} else if (const auto result = device->CreateBuffer(&desc, nullptr, staging.put()); FAILED(result)) {
				ReportFailure(result);
				return false;
			}
			if (!capacity)
				capacity = desc.ByteWidth;
			Util::SetResourceName(staging.get(), "%s", name);
			UINT offset = 0;
			for (auto& copy : copies) {
				const D3D11_BOX box{ copy.first, 0, 0, copy.first + copy.bytes, 1, 1 };
				context->CopySubresourceRegion(staging.get(), 0, offset, 0, 0, copy.buffer.get(), 0, &box);
				offset += copy.bytes;
				copy.buffer = nullptr;
			}
			return true;
		}

		/** @brief Return false while the copy is in flight, discarding incomplete meshes on device failure. */
		template <class T>
		[[nodiscard]] bool Ready(ID3D11DeviceContext* context, std::vector<T>& meshes)
		{
			if (!staging)
				return true;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			const auto status = context->Map(staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
			if (status == DXGI_ERROR_WAS_STILL_DRAWING)
				return false;
			if (SUCCEEDED(status)) {
				constexpr UINT kSlice = 1u << 20;
				UINT budget = kSlice;
				auto* data = static_cast<const uint8_t*>(mapped.pData);
				while (budget && copyIndex < copies.size()) {
					const auto& copy = copies[copyIndex];
					const auto bytes = std::min(budget, copy.bytes - copied);
					std::memcpy(static_cast<uint8_t*>(copy.destination) + copied, data + sourceOffset, bytes);
					budget -= bytes;
					copied += bytes;
					sourceOffset += bytes;
					if (copied == copy.bytes) {
						copied = 0;
						++copyIndex;
					}
				}
				context->Unmap(staging.get(), 0);
				if (copyIndex < copies.size())
					return false;
				recycled = std::move(staging);
			} else {
				ReportFailure(status);
				meshes.clear();
			}
			copies.clear();
			staging = nullptr;
			return true;
		}

	private:
		struct Copy
		{
			winrt::com_ptr<ID3D11Buffer> buffer;
			void* destination;
			UINT first, bytes;
		};

		static void ReportFailure(HRESULT error)
		{
			static Util::OnceFlag reported;
			if (reported.First())
				logger::warn("DX12 illumination geometry readback failed (0x{:08X}), retrying on the next scan", uint32_t(error));
		}

		size_t maxCopies;
		std::vector<Copy> copies;
		size_t copyIndex = 0;
		UINT capacity = 0, sourceOffset = 0, copied = 0;
		winrt::com_ptr<ID3D11Buffer> staging, recycled;
	};
}
