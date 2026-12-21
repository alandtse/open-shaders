#include "GrassFlutterProbe.h"

#ifdef DEVBENCH_BRIDGE_ENABLED

#	include "Globals.h"
#	include "Utils/StagingReadbackRing.h"

#	include <DevBenchAPI.h>
#	include <DirectXPackedVector.h>

#	include <array>
#	include <atomic>
#	include <format>

namespace
{
	constexpr uint32_t kProbeCount = 4;
	constexpr std::size_t kReadbackDepth = 4;
	constexpr float kProbeSpacing = 64.0f;
	constexpr unsigned int kMinimumBuildNumber = 14200;

	struct Point
	{
		float x = 0.0f;
		float y = 0.0f;
	};

	struct State
	{
		Util::StagingReadbackRing<ID3D11Texture2D, kReadbackDepth> ring;
		std::array<std::atomic<float>, kProbeCount> latest{};
		std::array<Point, kProbeCount> points{};
		std::atomic<bool> valid = false;
		std::atomic<std::int32_t> latestAge = 0;
		std::uint64_t frame = 0;
		bool registered = false;
		bool latched = false;
	} state;

	bool SampleProbe(void* a_context, float* a_value, std::int32_t* a_sourceFrame)
	{
		if (!state.valid.load(std::memory_order_acquire))
			return false;
		*a_value = state.latest[reinterpret_cast<uintptr_t>(a_context)].load(std::memory_order_relaxed);
		*a_sourceFrame -= state.latestAge.load(std::memory_order_relaxed);
		return true;
	}

	void RegisterProbes(DevBenchAPI::IDevBenchInterface001* a_host)
	{
		state.registered = true;
		for (uintptr_t i = 0; i < kProbeCount; ++i) {
			const auto name = std::format("openshaders.grass.flutter.p{}", i);
			const auto description = std::format("Grass spring flutter (Response.w) at a fixed world point {} units from the first", i * static_cast<uintptr_t>(kProbeSpacing));
			a_host->RegisterProbe(name.c_str(), description.c_str(), &SampleProbe, reinterpret_cast<void*>(i));
		}
	}

	bool CreateRing()
	{
		if (state.ring.Created())
			return true;
		const D3D11_TEXTURE2D_DESC desc{
			.Width = kProbeCount,
			.Height = 1,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_STAGING,
			.CPUAccessFlags = D3D11_CPU_ACCESS_READ
		};
		try {
			state.ring.Create(globals::d3d::device, desc, "Wind::GrassFlutterProbe[%zu]");
		} catch (const winrt::hresult_error&) {
			return false;
		}
		return true;
	}

	bool TexelOf(const Point& a_point, float a_minimumX, float a_minimumY, float a_size, uint32_t a_textureSize, uint32_t& a_x, uint32_t& a_y)
	{
		const float u = (a_point.x - a_minimumX) / a_size;
		const float v = (a_point.y - a_minimumY) / a_size;
		if (u < 0.0f || v < 0.0f || u >= 1.0f || v >= 1.0f)
			return false;
		a_x = static_cast<uint32_t>(u * static_cast<float>(a_textureSize));
		a_y = static_cast<uint32_t>(v * static_cast<float>(a_textureSize));
		return true;
	}
}

void GrassFlutterProbe::Update(ID3D11DeviceContext* a_context, ID3D11Resource* a_response, float a_fieldMinimumX, float a_fieldMinimumY,
	float a_fieldSize, uint32_t a_textureSize, float a_playerX, float a_playerY)
{
	auto* host = DevBenchAPI::GetDevBenchInterface001();
	if (!host || host->GetBuildNumber() < kMinimumBuildNumber || a_textureSize == 0 || a_fieldSize <= 0.0f)
		return;
	if (!state.registered)
		RegisterProbes(host);
	if (!CreateRing())
		return;

	++state.frame;
	state.ring.Poll(a_context, [](const auto& a_slot, auto a_mapped) {
		const auto* halves = static_cast<const uint16_t*>(a_mapped[0].pData);
		for (uint32_t i = 0; i < kProbeCount; ++i)
			state.latest[i].store(DirectX::PackedVector::XMConvertHalfToFloat(halves[i * 4 + 3]), std::memory_order_relaxed);
		state.latestAge.store(static_cast<std::int32_t>(state.frame - a_slot.frame), std::memory_order_relaxed);
		state.valid.store(true, std::memory_order_release);
	});

	std::array<uint32_t, kProbeCount> texelX{};
	std::array<uint32_t, kProbeCount> texelY{};
	bool inside = state.latched;
	for (uint32_t i = 0; inside && i < kProbeCount; ++i)
		inside = TexelOf(state.points[i], a_fieldMinimumX, a_fieldMinimumY, a_fieldSize, a_textureSize, texelX[i], texelY[i]);
	if (!inside) {
		for (uint32_t i = 0; i < kProbeCount; ++i)
			state.points[i] = { a_playerX + static_cast<float>(i) * kProbeSpacing, a_playerY };
		state.latched = true;
		state.valid.store(false, std::memory_order_release);
		state.ring.Reset();
		for (uint32_t i = 0; i < kProbeCount; ++i) {
			if (!TexelOf(state.points[i], a_fieldMinimumX, a_fieldMinimumY, a_fieldSize, a_textureSize, texelX[i], texelY[i]))
				return;
		}
	}

	auto* slot = state.ring.Acquire();
	if (!slot)
		return;
	for (uint32_t i = 0; i < kProbeCount; ++i) {
		const D3D11_BOX box{ texelX[i], texelY[i], 0, texelX[i] + 1, texelY[i] + 1, 1 };
		a_context->CopySubresourceRegion(slot->resources[0].get(), 0, i, 0, 0, a_response, 0, &box);
	}
	state.ring.Submit(*slot, state.frame);
}

#else

void GrassFlutterProbe::Update(ID3D11DeviceContext*, ID3D11Resource*, float, float, float, uint32_t, float, float)
{}

#endif
