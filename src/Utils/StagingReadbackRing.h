#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <variant>

namespace Util
{
	void SetResourceName(ID3D11DeviceChild* Resource, const char* Format, ...);

	/**
	 * @brief A fixed ring of CPU-readable staging resources for GPU results read back a few frames later, never stalling.
	 * @details Copy into a slot from Acquire, mark it with Submit, and call Poll each frame. Poll maps pending slots
	 * oldest first with DO_NOT_WAIT: a finished slot goes to the callback and becomes free, a slot the GPU is still
	 * writing stays pending, and a slot whose Map fails outright is freed without a callback.
	 * @tparam Resource ID3D11Buffer, ID3D11Texture1D, ID3D11Texture2D or ID3D11Texture3D.
	 * @tparam Count Number of slots, which is the deepest latency the ring absorbs before Acquire returns null.
	 * @tparam Meta Per-slot data the caller records at submit time and reads in the callback.
	 * @tparam PerSlot Resources copied and mapped together per slot; a slot is read only when all of them are ready.
	 */
	template <class Resource, std::size_t Count, class Meta = std::monostate, std::size_t PerSlot = 1>
	class StagingReadbackRing
	{
	public:
		struct Slot
		{
			std::array<winrt::com_ptr<Resource>, PerSlot> resources;
			Meta meta{};
			std::uint64_t frame{};
			std::uint64_t serial{};
			bool pending{};
		};

		/** @brief Options for Poll. */
		struct PollOptions
		{
			/** @brief Stop at the oldest slot the GPU is still writing, so results are consumed strictly in order. */
			bool stopAtBusy = false;
			/** @brief Leave a slot unread until @p currentFrame is at least this many frames past its submit frame. */
			std::uint64_t minimumAge = 0;
			std::uint64_t currentFrame = 0;
		};

		/**
		 * @brief Creates resource @p a_perSlotIndex of every slot from @p a_desc and names it @p a_nameFormat with the slot index.
		 * @param a_nameFormat printf format taking the slot index as `%zu`.
		 */
		template <class Desc>
		void Create(ID3D11Device* a_device, const Desc& a_desc, const char* a_nameFormat, std::size_t a_perSlotIndex = 0)
		{
			for (std::size_t index = 0; index < Count; ++index) {
				auto& resource = slots[index].resources[a_perSlotIndex];
				resource = nullptr;
				CreateResource(a_device, a_desc, resource.put());
				SetResourceName(resource.get(), a_nameFormat, index);
			}
			Reset();
		}

		/** @brief Releases every resource and clears all slots. */
		void Release() noexcept { slots = {}; }

		/** @brief Marks every slot free without reading it; pending results are dropped. */
		void Reset() noexcept
		{
			for (auto& slot : slots)
				slot.pending = false;
		}

		/** @brief Whether Create has run. */
		[[nodiscard]] bool Created() const noexcept { return slots[0].resources[0] != nullptr; }

		/** @brief Whether a submitted result has not been read yet. */
		[[nodiscard]] bool HasPending() const noexcept { return std::ranges::any_of(slots, &Slot::pending); }

		/** @brief A free slot to copy into, or null while every slot is still pending. */
		[[nodiscard]] Slot* Acquire() noexcept
		{
			const auto found = std::ranges::find_if(slots, [](const Slot& a_slot) { return !a_slot.pending && a_slot.resources[0]; });
			return found == slots.end() ? nullptr : &*found;
		}

		/** @brief Marks @p a_slot pending once its copies are queued; @p a_frame is the caller's frame counter. */
		void Submit(Slot& a_slot, std::uint64_t a_frame) noexcept
		{
			a_slot.frame = a_frame;
			a_slot.serial = ++nextSerial;
			a_slot.pending = true;
		}

		/**
		 * @brief Reads every finished slot, oldest first.
		 * @param a_callback Called as `a_callback(const Slot&, std::span<const D3D11_MAPPED_SUBRESOURCE, PerSlot>)` while mapped.
		 * @return S_OK, or the first Map failure other than DXGI_ERROR_WAS_STILL_DRAWING.
		 */
		template <class Callback>
		HRESULT Poll(ID3D11DeviceContext* a_context, Callback&& a_callback, const PollOptions& a_options = {})
		{
			std::array<Slot*, Count> order{};
			std::size_t pendingCount = 0;
			for (auto& slot : slots)
				if (slot.pending)
					order[pendingCount++] = &slot;
			std::sort(order.begin(), order.begin() + pendingCount, [](const Slot* a_left, const Slot* a_right) { return a_left->serial < a_right->serial; });

			HRESULT failure = S_OK;
			for (std::size_t n = 0; n < pendingCount; ++n) {
				auto& slot = *order[n];
				if (a_options.currentFrame - slot.frame < a_options.minimumAge) {
					if (a_options.stopAtBusy)
						break;
					continue;
				}
				std::array<D3D11_MAPPED_SUBRESOURCE, PerSlot> mapped{};
				HRESULT result = S_OK;
				std::size_t mappedCount = 0;
				for (; mappedCount < PerSlot; ++mappedCount) {
					result = a_context->Map(slot.resources[mappedCount].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped[mappedCount]);
					if (FAILED(result))
						break;
				}
				if (FAILED(result)) {
					Unmap(a_context, slot, mappedCount);
					if (result == DXGI_ERROR_WAS_STILL_DRAWING) {
						if (a_options.stopAtBusy)
							break;
						continue;
					}
					slot.pending = false;
					if (SUCCEEDED(failure))
						failure = result;
					continue;
				}
				a_callback(std::as_const(slot), std::span<const D3D11_MAPPED_SUBRESOURCE, PerSlot>(mapped));
				Unmap(a_context, slot, PerSlot);
				slot.pending = false;
			}
			return failure;
		}

	private:
		static void CreateResource(ID3D11Device* a_device, const D3D11_BUFFER_DESC& a_desc, ID3D11Buffer** a_out)
		{
			winrt::check_hresult(a_device->CreateBuffer(&a_desc, nullptr, a_out));
		}

		static void CreateResource(ID3D11Device* a_device, const D3D11_TEXTURE1D_DESC& a_desc, ID3D11Texture1D** a_out)
		{
			winrt::check_hresult(a_device->CreateTexture1D(&a_desc, nullptr, a_out));
		}

		static void CreateResource(ID3D11Device* a_device, const D3D11_TEXTURE2D_DESC& a_desc, ID3D11Texture2D** a_out)
		{
			winrt::check_hresult(a_device->CreateTexture2D(&a_desc, nullptr, a_out));
		}

		static void CreateResource(ID3D11Device* a_device, const D3D11_TEXTURE3D_DESC& a_desc, ID3D11Texture3D** a_out)
		{
			winrt::check_hresult(a_device->CreateTexture3D(&a_desc, nullptr, a_out));
		}

		static void Unmap(ID3D11DeviceContext* a_context, Slot& a_slot, std::size_t a_count)
		{
			for (std::size_t index = 0; index < a_count; ++index)
				a_context->Unmap(a_slot.resources[index].get(), 0);
		}

		std::array<Slot, Count> slots{};
		std::uint64_t nextSerial{};
	};
}
