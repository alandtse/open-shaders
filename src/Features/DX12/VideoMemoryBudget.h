#pragma once
#include <cstdint>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <mutex>
#include <winrt/base.h>

namespace DX12Native
{
	/** @brief Policy and queries for local video-memory budget headroom. */
	struct VideoMemoryBudget
	{
		/** @brief Bytes in one mebibyte. */
		static constexpr uint64_t kMiB = 1024ull * 1024ull;
		/** @brief Percentage of the adapter budget reserved as video-memory headroom. */
		static constexpr uint32_t kHeadroomPercent = 4;

		/** @brief Computes the headroom reserved for an adapter budget. */
		static constexpr uint64_t Reserve(uint64_t budget)
		{
			return (budget / 100) * kHeadroomPercent + ((budget % 100) * kHeadroomPercent) / 100;
		}

		/** @brief Queried local video-memory budget and effective allowance. */
		struct Snapshot
		{
			uint64_t localBudget = 0, localUsage = 0;
			uint64_t effectiveBytes = 0;
		};

		/** @brief Applies DXGI headroom to tracked allocations without double-counting. */
		static Snapshot Evaluate(uint64_t budget, uint64_t usage, uint64_t trackedBytes)
		{
			Snapshot result{};
			if (!budget)
				return result;
			result.localBudget = budget;
			result.localUsage = usage;
			const auto headroom = budget > usage ? budget - usage : 0ull;
			const auto reserve = Reserve(budget);
			const auto usable = headroom > reserve ? headroom - reserve : 0ull;
			result.effectiveBytes = trackedBytes > UINT64_MAX - usable ? UINT64_MAX : trackedBytes + usable;
			return result;
		}

		/** @brief Queries an adapter's local video-memory budget and evaluates it. */
		static Snapshot QueryAdapter(IDXGIAdapter3* adapter, uint64_t trackedBytes)
		{
			DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) ||
				info.Budget == 0)
				return {};
			return Evaluate(info.Budget, info.CurrentUsage, trackedBytes);
		}

		/** @brief Queries the device adapter's video-memory budget; safe to call from any thread. */
		static Snapshot Query(ID3D12Device* device, uint64_t trackedBytes)
		{
			return device ? QueryAdapter(SharedAdapter(device->GetAdapterLuid()).get(), trackedBytes) : Snapshot{};
		}

	private:
		// Creating a DXGI factory enumerates every adapter, so the handle outlives the query.
		static winrt::com_ptr<IDXGIAdapter3> SharedAdapter(LUID luid)
		{
			static std::mutex mutex;
			static winrt::com_ptr<IDXGIAdapter3> adapter;
			static LUID adapterLuid{};
			std::scoped_lock lock(mutex);
			if (!adapter || adapterLuid.LowPart != luid.LowPart || adapterLuid.HighPart != luid.HighPart) {
				adapter = nullptr;
				winrt::com_ptr<IDXGIFactory4> factory;
				if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))) &&
					SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(adapter.put()))))
					adapterLuid = luid;
			}
			return adapter;
		}
	};
}
