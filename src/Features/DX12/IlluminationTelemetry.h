#pragma once

#include "GraphicsBackend.h"
#include "NativeResourceUpload.h"
#include "Utils/TracyZones.h"

#include <array>
#include <cstdint>
#include <cstddef>
#include <utility>
#include <directx/d3dx12.h>

namespace DX12Native
{
	/** @brief Fence-owned ray and reconstruction measurements, read only on submission retirement. */
	struct IlluminationTelemetry
	{
		static constexpr UINT kCounterBytes = 32 * sizeof(uint32_t);
		winrt::com_ptr<ID3D12Resource> counters;
#ifdef TRACY_ENABLE
		enum Point : UINT { Begin, MaterialsDone, RaysDone, ReconstructionDone, Count };
		winrt::com_ptr<ID3D12Resource> readback, zero;
		winrt::com_ptr<ID3D12QueryHeap> queries;
		uint64_t frequency = 0;
#endif

		void Prepare(const GraphicsBackend& backend)
		{
			if (counters)
				return;
			auto* device = backend.d3d12Device.get();
			counters = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT,
				CD3DX12_RESOURCE_DESC::Buffer(kCounterBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RaytracedIllumination::Counters");
#ifdef TRACY_ENABLE
			const D3D12_QUERY_HEAP_DESC desc{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Count, 0 };
			if (FAILED(backend.commandQueue->GetTimestampFrequency(&frequency)) || !frequency ||
				FAILED(device->CreateQueryHeap(&desc, IID_PPV_ARGS(queries.put()))))
				return;
			queries->SetName(L"RaytracedIllumination::Timestamps");
			try {
				zero = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, CD3DX12_RESOURCE_DESC::Buffer(kCounterBytes),
					D3D12_RESOURCE_STATE_GENERIC_READ, L"RaytracedIllumination::ResetCounters");
				const std::array<uint32_t, kCounterBytes / sizeof(uint32_t)> empty{};
				Util::WriteNativeUpload(zero.get(), empty.data(), kCounterBytes);
				readback = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_READBACK,
					CD3DX12_RESOURCE_DESC::Buffer(kCounterBytes + sizeof(uint64_t) * Count),
					D3D12_RESOURCE_STATE_COPY_DEST, L"RaytracedIllumination::Statistics");
			} catch (...) {
				queries = nullptr;
				zero = nullptr;
			}
#endif
		}

		bool Start([[maybe_unused]] ID3D12GraphicsCommandList* list) const
		{
#ifdef TRACY_ENABLE
			if (readback) {
				D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(counters.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
				list->ResourceBarrier(1, &barrier);
				list->CopyBufferRegion(counters.get(), 0, zero.get(), 0, kCounterBytes);
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
				list->ResourceBarrier(1, &barrier);
				list->EndQuery(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, Begin);
				return true;
			}
#endif
			return false;
		}

		void AfterMaterials([[maybe_unused]] ID3D12GraphicsCommandList* list) const
		{
#ifdef TRACY_ENABLE
			if (readback)
				list->EndQuery(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, MaterialsDone);
#endif
		}

		void AfterRays([[maybe_unused]] ID3D12GraphicsCommandList* list) const
		{
#ifdef TRACY_ENABLE
			if (readback)
				list->EndQuery(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, RaysDone);
#endif
		}

		void Finish([[maybe_unused]] ID3D12GraphicsCommandList* list) const
		{
#ifdef TRACY_ENABLE
			if (!readback)
				return;
			list->EndQuery(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, ReconstructionDone);
			list->ResolveQueryData(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, Count, readback.get(), kCounterBytes);
			D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(counters.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
			list->ResourceBarrier(1, &barrier);
			list->CopyBufferRegion(readback.get(), 0, counters.get(), 0, kCounterBytes);
			std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			list->ResourceBarrier(1, &barrier);
#endif
		}

		void Collect() const
		{
#ifdef TRACY_ENABLE
			const D3D12_RANGE read{ 0, kCounterBytes + sizeof(uint64_t) * Count };
			void* data = nullptr;
			if (!readback || FAILED(readback->Map(0, &read, &data)))
				return;
			const auto* counts = static_cast<const uint32_t*>(data);
			const auto* ticks = reinterpret_cast<const uint64_t*>(static_cast<const std::byte*>(data) + kCounterBytes);
			const double scale = 1000.0 / double(frequency);
			if (ticks[Begin] <= ticks[MaterialsDone] && ticks[MaterialsDone] <= ticks[RaysDone] && ticks[RaysDone] <= ticks[ReconstructionDone]) {
				TracyPlot("DX12.Illumination.MaterialsGpuMs", double(ticks[MaterialsDone] - ticks[Begin]) * scale);
				TracyPlot("DX12.Illumination.TraceGpuMs", double(ticks[RaysDone] - ticks[MaterialsDone]) * scale);
				TracyPlot("DX12.Illumination.ReconstructionGpuMs", double(ticks[ReconstructionDone] - ticks[RaysDone]) * scale);
			}
			TracyPlot("DX12.Illumination.MissingSurface", int64_t(counts[0]));
			TracyPlot("DX12.Illumination.GIRays", int64_t(counts[1]));
			TracyPlot("DX12.Illumination.AOOnlyRays", int64_t(counts[2]));
			TracyPlot("DX12.Illumination.SharedAORays", int64_t(counts[3]));
			TracyPlot("DX12.Illumination.OpaqueReflectionRays", int64_t(counts[4]));
			TracyPlot("DX12.Illumination.WaterRays", int64_t(counts[5]));
			TracyPlot("DX12.Illumination.ScreenHits", int64_t(counts[6]));
			TracyPlot("DX12.Illumination.CacheHits", int64_t(counts[7]));
			TracyPlot("DX12.Illumination.OffscreenShades", int64_t(counts[8]));
			TracyPlot("DX12.Illumination.LightCandidates", int64_t(counts[9]));
			TracyPlot("DX12.Illumination.MovingQueries", int64_t(counts[10]));
			TracyPlot("DX12.Illumination.OpaqueReceivers", int64_t(counts[11]));
			TracyPlot("DX12.Illumination.CacheFallback", int64_t(counts[12]));
			TracyPlot("DX12.Illumination.SecondaryShadowQueries", int64_t(counts[13]));
			TracyPlot("DX12.Reflections.CacheProbesSkipped", int64_t(counts[14]));
			TracyPlot("DX12.Reflections.CacheProbesDeferred", int64_t(counts[15]));
			TracyPlot("DX12.Reflections.GlowConverted", int64_t(counts[31]));
			TracyPlot("DX12.Illumination.FreshGI", int64_t(counts[16]));
			TracyPlot("DX12.Illumination.FreshAO", int64_t(counts[17]));
			TracyPlot("DX12.Illumination.FreshReflections", int64_t(counts[18]));
			TracyPlot("DX12.Illumination.RejectedGI", int64_t(counts[19]));
			TracyPlot("DX12.Illumination.RejectedAO", int64_t(counts[20]));
			TracyPlot("DX12.Illumination.RejectedReflections", int64_t(counts[21]));
			const auto percent = [&](size_t i, uint32_t samples) {
				return samples ? 100.0 * counts[i] / samples : 0.0;
			};
			TracyPlot("DX12.Illumination.MissingSurfacePct", percent(0, counts[0] + counts[11]));
			TracyPlot("DX12.GI.FreshPct", percent(16, counts[22]));
			TracyPlot("DX12.AO.FreshPct", percent(17, counts[23]));
			TracyPlot("DX12.Reflections.FreshPct", percent(18, counts[24]));
			TracyPlot("DX12.GI.OutsideHistory", int64_t(counts[25]));
			TracyPlot("DX12.AO.OutsideHistory", int64_t(counts[26]));
			TracyPlot("DX12.Reflections.OutsideHistory", int64_t(counts[27]));
			TracyPlot("DX12.GI.RejectedInside", int64_t(counts[28]));
			TracyPlot("DX12.AO.RejectedInside", int64_t(counts[29]));
			TracyPlot("DX12.Reflections.RejectedInside", int64_t(counts[30]));
			const D3D12_RANGE noWrite{};
			readback->Unmap(0, &noWrite);
#endif
		}
	};
}
