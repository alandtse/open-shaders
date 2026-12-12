#include "Features/ScreenSpacePhysicalParticles/Fields/WindFieldReadback.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

using ScreenSpacePhysicalParticles::kWindCascadeCount;
using ScreenSpacePhysicalParticles::WindFieldReadback;
using ScreenSpacePhysicalParticles::WindFieldSnapshot;

namespace
{
	/** @brief How long to wait for WARP to finish copies a test expects to read back. */
	constexpr auto kReadbackTimeout = std::chrono::seconds(10);
	/** @brief How long to keep polling when a test expects nothing to be read back. */
	constexpr auto kNoReadbackWindow = std::chrono::milliseconds(100);
	constexpr std::array<UINT, kWindCascadeCount> kWidths{ 2, 3, 3, 4 };
	constexpr std::array<UINT, kWindCascadeCount> kDepths{ 1, 2, 3, 2 };

	struct WindCascades
	{
		WindCascades()
		{
			const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
			REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1,
				D3D11_SDK_VERSION, device.put(), nullptr, context.put())));
			for (unsigned i = 0; i < kWindCascadeCount; ++i) {
				const D3D11_TEXTURE3D_DESC desc{ kWidths[i], kWidths[i], kDepths[i], 1, DXGI_FORMAT_R32G32B32A32_FLOAT,
					D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
				REQUIRE(SUCCEEDED(device->CreateTexture3D(&desc, nullptr, textures[i].put())));
				REQUIRE(SUCCEEDED(device->CreateShaderResourceView(textures[i].get(), nullptr, views[i].put())));
				rawViews[i] = views[i].get();
			}
		}

		/** @brief Fills every texel of every cascade with @p a_base plus its cascade and linear cell index. */
		void Fill(float a_base)
		{
			for (unsigned i = 0; i < kWindCascadeCount; ++i) {
				std::vector<std::array<float, 4>> cells(kWidths[i] * kWidths[i] * kDepths[i]);
				for (std::size_t n = 0; n < cells.size(); ++n)
					cells[n] = { a_base + i * 100.0F + n, 0.0F, 0.0F, 0.0F };
				const UINT row = kWidths[i] * sizeof(cells[0]);
				context->UpdateSubresource(textures[i].get(), 0, nullptr, cells.data(), row, row * kWidths[i]);
			}
		}

		/** @brief Polls until a snapshot is published or @p a_timeout passes, flushing between attempts so WARP finishes the copies. */
		std::shared_ptr<WindFieldSnapshot> PollSnapshot(WindFieldReadback& a_readback, std::chrono::milliseconds a_timeout = kReadbackTimeout)
		{
			for (const auto deadline = std::chrono::steady_clock::now() + a_timeout; std::chrono::steady_clock::now() < deadline;) {
				context->Flush();
				if (auto snapshot = a_readback.Poll(context.get()))
					return snapshot;
				std::this_thread::yield();
			}
			return {};
		}

		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;
		std::array<winrt::com_ptr<ID3D11Texture3D>, kWindCascadeCount> textures;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kWindCascadeCount> views;
		std::array<ID3D11ShaderResourceView*, kWindCascadeCount> rawViews{};
	};

	WindFieldSnapshot Mapping(std::uint32_t a_frame)
	{
		WindFieldSnapshot mapping;
		mapping.frame = a_frame;
		mapping.epoch = 7;
		for (unsigned i = 0; i < kWindCascadeCount; ++i) {
			mapping.cascades[i].origin = { float(i), 0.0F, 0.0F };
			mapping.cascades[i].cellSize = 10.0F * (i + 1);
		}
		return mapping;
	}
}

TEST_CASE("WindFieldReadback copies every cascade with its mapping", "[sspp][wind]")
{
	WindCascades w;
	WindFieldReadback readback;
	w.Fill(0.0F);
	REQUIRE(readback.Queue(w.device.get(), w.context.get(), w.rawViews, Mapping(5), 1));
	CHECK_FALSE(readback.Queue(w.device.get(), w.context.get(), w.rawViews, Mapping(5), 1));

	const auto snapshot = w.PollSnapshot(readback);
	REQUIRE(snapshot);
	CHECK(snapshot->frame == 5);
	CHECK(snapshot->epoch == 7);
	for (unsigned i = 0; i < kWindCascadeCount; ++i) {
		const auto& grid = snapshot->cascades[i];
		CHECK(grid.width == kWidths[i]);
		CHECK(grid.height == kDepths[i]);
		CHECK(grid.cellSize == 10.0F * (i + 1));
		REQUIRE(grid.cells.size() == kWidths[i] * kWidths[i] * kDepths[i]);
		for (std::size_t n = 0; n < grid.cells.size(); ++n)
			CHECK(grid.cells[n][0] == i * 100.0F + n);
	}
}

TEST_CASE("WindFieldReadback never publishes a copy older than one it already published", "[sspp][wind]")
{
	WindCascades w;
	WindFieldReadback readback;
	w.Fill(0.0F);
	REQUIRE(readback.Queue(w.device.get(), w.context.get(), w.rawViews, Mapping(1), 1));
	w.Fill(1000.0F);
	REQUIRE(readback.Queue(w.device.get(), w.context.get(), w.rawViews, Mapping(2), 2));

	std::vector<std::uint32_t> frames;
	while (frames.empty() || frames.back() != 2) {
		const auto snapshot = w.PollSnapshot(readback);
		REQUIRE(snapshot);
		frames.push_back(snapshot->frame);
		CHECK(snapshot->cascades[0].cells[0][0] == (snapshot->frame == 2 ? 1000.0F : 0.0F));
	}
	CHECK((frames == std::vector<std::uint32_t>{ 2 } || frames == std::vector<std::uint32_t>{ 1, 2 }));
	for (int attempt = 0; attempt < 10; ++attempt) {
		w.context->Flush();
		CHECK_FALSE(readback.Poll(w.context.get()));
	}
}

TEST_CASE("WindFieldReadback Reset drops queued copies", "[sspp][wind]")
{
	WindCascades w;
	WindFieldReadback readback;
	w.Fill(0.0F);
	REQUIRE(readback.Queue(w.device.get(), w.context.get(), w.rawViews, Mapping(1), 1));
	readback.Reset();
	CHECK_FALSE(w.PollSnapshot(readback, kNoReadbackWindow));
	CHECK(readback.Queue(w.device.get(), w.context.get(), w.rawViews, Mapping(1), 1));
}
