#include "GpuPass.h"

#include "Globals.h"
#include "State.h"
#include "Utils/FeatureNames.h"

#include <mutex>
#include <set>
#include <string>

namespace
{
	struct GpuPassCapabilityRegistry
	{
		std::mutex mutex;
		std::set<std::string, std::less<>> features;
	};

	GpuPassCapabilityRegistry& GetGpuPassCapabilityRegistry()
	{
		static GpuPassCapabilityRegistry registry;
		return registry;
	}
}

bool GpuPassCapabilities::Register(std::string_view passName)
{
	const auto feature = Util::ParseFeatureName(passName).feature;
	if (feature.empty())
		return false;

	// The registry is append-only, so successful registrations remain valid on every thread.
	thread_local std::set<std::string, std::less<>> registeredFeatures;
	if (registeredFeatures.contains(feature))
		return true;

	auto& registry = GetGpuPassCapabilityRegistry();
	std::scoped_lock lock(registry.mutex);
	if (!registry.features.contains(feature))
		registry.features.emplace(feature);
	registeredFeatures.emplace(feature);
	return true;
}

bool GpuPassCapabilities::Contains(std::string_view feature)
{
	auto& registry = GetGpuPassCapabilityRegistry();
	std::scoped_lock lock(registry.mutex);
	return registry.features.contains(feature);
}

#ifdef TRACY_ENABLE
ScopedGpuPass::ScopedGpuPass(const tracy::SourceLocationData* srcloc, std::string_view name, GpuPassSpan span)
{
	auto* profiler = globals::profiler;
	auto* state = globals::state;

	// BeginPass returns false at capacity; EndPass below must not fire for a
	// pass that never opened.
	if (profiler)
		profilerActive = profiler->BeginPass(name, false);

	// See GpuPassSpan's comment in GpuPass.h.
	if (span == GpuPassSpan::Scoped)
		cpuZone.emplace(srcloc, -1, true);

	if (state && state->tracyCtx) {
		gpuZone.emplace(state->tracyCtx, srcloc, true);
	}

	// BeginAnnotation, not BeginPerfEvent: the latter also opens a Tracy CPU
	// zone, duplicating the one above.
	if (state && state->frameAnnotations) {
		state->BeginAnnotation(name);
		annotationOpen = true;
	}
}
#endif

ScopedGpuPass::ScopedGpuPass(std::string_view name, [[maybe_unused]] GpuPassSpan span)
{
	auto* profiler = globals::profiler;
	auto* state = globals::state;

	// BeginPass returns false at capacity; EndPass below must not fire for a
	// pass that never opened.
	if (profiler)
		profilerActive = profiler->BeginPass(name, false);

#ifdef TRACY_ENABLE
	// Each call allocates its own one-shot srcloc buffer; do not cache and reuse it
	// across calls, Tracy frees it after this zone is serialized.
	// See GpuPassSpan's comment in GpuPass.h.
	if (span == GpuPassSpan::Scoped) {
		cpuZone.emplace(
			uint32_t(0),
			"GpuPass", sizeof("GpuPass") - 1,
			"ScopedGpuPass", sizeof("ScopedGpuPass") - 1,
			name.data(), name.size(),
			uint32_t(0), -1, true);
	}

	if (state && state->tracyCtx) {
		gpuZone.emplace(state->tracyCtx,
			uint32_t(0),
			"GpuPass", sizeof("GpuPass") - 1,
			"ScopedGpuPass", sizeof("ScopedGpuPass") - 1,
			name.data(), name.size(),
			0, true);
	}
#endif

	// BeginAnnotation, not BeginPerfEvent: the latter also opens a Tracy CPU
	// zone, duplicating the one above.
	if (state && state->frameAnnotations) {
		state->BeginAnnotation(name);
		annotationOpen = true;
	}
}

ScopedGpuPass::~ScopedGpuPass()
{
	auto* state = globals::state;

	if (annotationOpen && state)
		state->EndAnnotation();

#ifdef TRACY_ENABLE
	gpuZone.reset();
	cpuZone.reset();
#endif

	if (profilerActive)
		globals::profiler->EndPass(false);
}
