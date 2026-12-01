#include "Diagnostics.h"

#include "Globals.h"
#include <dxgi1_4.h>
#include <psapi.h>

namespace NRDRendering
{
	void LogMemory(const char* phase, uint32_t width, uint32_t height)
	{
		constexpr uint64_t MiB = 1024ull * 1024ull;
		MEMORYSTATUSEX mem{};
		mem.dwLength = sizeof(mem);
		if (GlobalMemoryStatusEx(&mem))
			logger::info("[NRD] {} {}x{}: physical available={} MiB, process commit headroom={} MiB (limit={} MiB)",
				phase, width, height, mem.ullAvailPhys / MiB, mem.ullAvailPageFile / MiB, mem.ullTotalPageFile / MiB);
		PERFORMANCE_INFORMATION perf{};
		perf.cb = sizeof(perf);
		if (K32GetPerformanceInfo(&perf, sizeof(perf)))
			logger::info("[NRD] {}: system commit={} MiB / limit={} MiB", phase, uint64_t(perf.CommitTotal) * perf.PageSize / MiB, uint64_t(perf.CommitLimit) * perf.PageSize / MiB);
		winrt::com_ptr<IDXGIDevice> dxgiDevice;
		if (globals::d3d::device && SUCCEEDED(globals::d3d::device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put())))) {
			winrt::com_ptr<IDXGIAdapter> adapter;
			if (SUCCEEDED(dxgiDevice->GetAdapter(adapter.put()))) {
				if (auto adapter3 = adapter.try_as<IDXGIAdapter3>()) {
					DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
					if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
						logger::info("[NRD] {}: local GPU memory usage={} MiB / budget={} MiB", phase, memory.CurrentUsage / MiB, memory.Budget / MiB);
				}
			}
		}
	}
}
