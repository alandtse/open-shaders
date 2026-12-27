#include "Utils/IsolatedContextState.h"

#include <catch2/catch_test_macros.hpp>
#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

namespace Util
{
	void SetResourceName(ID3D11DeviceChild* Resource, const char* Format, ...);
}

namespace
{
	using Util::ScopedContextStateSwap;
	using winrt::com_ptr;

	constexpr UINT kWidth = 1920;
	constexpr UINT kHeight = 1080;
	constexpr UINT kCaptureSize = 1024;
	constexpr UINT kWorldStencil = 7;
	constexpr D3D11_VIEWPORT kWorld{ 0, 0, kWidth, kHeight, 0, 1 };
	constexpr D3D11_VIEWPORT kCapture{ 0, 0, kCaptureSize, kCaptureSize, 0, 1 };

	struct WorldDraw
	{
		com_ptr<ID3D11Device1> device;
		com_ptr<ID3D11DeviceContext1> context;
		com_ptr<ID3DDeviceContextState> isolated;
		com_ptr<ID3D11Texture2D> target, staging;
		com_ptr<ID3D11RenderTargetView> rtv;
		com_ptr<ID3D11DepthStencilView> worldDepth, captureDepth;
		com_ptr<ID3D11DepthStencilState> requested, reversed, capture, reversedCapture;
		com_ptr<ID3D11VertexShader> vs;
		com_ptr<ID3D11PixelShader> ps;

		WorldDraw()
		{
			constexpr D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
			com_ptr<ID3D11Device> base;
			com_ptr<ID3D11DeviceContext> immediate;
			REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1,
				D3D11_SDK_VERSION, base.put(), nullptr, immediate.put())));
			device = base.as<ID3D11Device1>();
			context = immediate.as<ID3D11DeviceContext1>();
			REQUIRE(SUCCEEDED(device->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, isolated.put())));
			Util::SetResourceName(isolated.get(), "ContextSwapTest::PrivateState");

			D3D11_TEXTURE2D_DESC desc{ kWidth, kHeight, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET };
			REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, target.put())));
			Util::SetResourceName(target.get(), "ContextSwapTest::Color");
			REQUIRE(SUCCEEDED(device->CreateRenderTargetView(target.get(), nullptr, rtv.put())));
			Util::SetResourceName(rtv.get(), "ContextSwapTest::Color RTV");
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, staging.put())));
			Util::SetResourceName(staging.get(), "ContextSwapTest::Readback");
			worldDepth = DepthView(kWidth, kHeight, DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, "World");
			captureDepth = DepthView(kCaptureSize, kCaptureSize, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D32_FLOAT, "Water");
			requested = DepthState(D3D11_COMPARISON_LESS_EQUAL);
			reversed = DepthState(D3D11_COMPARISON_GREATER_EQUAL);
			capture = DepthState(D3D11_COMPARISON_LESS);
			reversedCapture = DepthState(D3D11_COMPARISON_GREATER);

			constexpr std::string_view shader = R"(
				float4 VS(uint id : SV_VertexID) : SV_Position {
					return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0.5, 1);
				}
				float4 PS() : SV_Target { return 1; })";
			com_ptr<ID3DBlob> vertex, pixel;
			REQUIRE(SUCCEEDED(D3DCompile(shader.data(), shader.size(), nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, vertex.put(), nullptr)));
			REQUIRE(SUCCEEDED(D3DCompile(shader.data(), shader.size(), nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, pixel.put(), nullptr)));
			REQUIRE(SUCCEEDED(device->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, vs.put())));
			Util::SetResourceName(vs.get(), "ContextSwapTest::FullscreenVS");
			REQUIRE(SUCCEEDED(device->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, ps.put())));
			Util::SetResourceName(ps.get(), "ContextSwapTest::WhitePS");
			ScopedContextStateSwap::TrackBindings(immediate.get());
		}

		~WorldDraw()
		{
			ScopedContextStateSwap::TrackBindings(nullptr);
			ScopedContextStateSwap::Bindings() = {};
		}

		com_ptr<ID3D11DepthStencilView> DepthView(UINT width, UINT height, DXGI_FORMAT format, DXGI_FORMAT viewFormat, const char* name)
		{
			D3D11_TEXTURE2D_DESC desc{ width, height, 1, 1, format, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL };
			const CD3D11_DEPTH_STENCIL_VIEW_DESC viewDesc(D3D11_DSV_DIMENSION_TEXTURE2D, viewFormat);
			com_ptr<ID3D11Texture2D> texture;
			com_ptr<ID3D11DepthStencilView> view;
			REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, texture.put())));
			Util::SetResourceName(texture.get(), "ContextSwapTest::%sDepth", name);
			REQUIRE(SUCCEEDED(device->CreateDepthStencilView(texture.get(), &viewDesc, view.put())));
			Util::SetResourceName(view.get(), "ContextSwapTest::%sDepth DSV", name);
			return view;
		}

		com_ptr<ID3D11DepthStencilState> DepthState(D3D11_COMPARISON_FUNC comparison)
		{
			CD3D11_DEPTH_STENCIL_DESC desc(D3D11_DEFAULT);
			desc.DepthFunc = comparison;
			com_ptr<ID3D11DepthStencilState> state;
			REQUIRE(SUCCEEDED(device->CreateDepthStencilState(&desc, state.put())));
			Util::SetResourceName(state.get(), "ContextSwapTest::Comparison%d", comparison);
			return state;
		}

		void BindWorld()
		{
			auto& bindings = ScopedContextStateSwap::Bindings();
			auto* view = rtv.get();
			context->OMSetRenderTargets(1, &view, worldDepth.get());
			CHECK(bindings.UpdateBoundDepthTarget(true));
			bindings.SetDepthStencilState(requested.get(), kWorldStencil, reversed.get());
			bindings.SetViewports(1, &kWorld, true);
			bindings.boundVertexShader = vs.get();
			bindings.pixelShaderBound = true;
			context->OMSetDepthStencilState(bindings.boundState, bindings.requestedStencilRef);
			context->RSSetViewports(bindings.requestedViewportCount, bindings.mappedViewports);
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->VSSetShader(vs.get(), nullptr, 0);
			context->PSSetShader(ps.get(), nullptr, 0);
		}

		void CaptureWater()
		{
			auto& bindings = ScopedContextStateSwap::Bindings();
			bindings.SetViewports(1, &kCapture, false);
			context->RSSetViewports(bindings.requestedViewportCount, bindings.mappedViewports);
			bindings.SetDepthStencilState(capture.get(), 0, capture.get());
			context->OMSetDepthStencilState(bindings.boundState, bindings.requestedStencilRef);
			context->OMSetRenderTargets(0, nullptr, captureDepth.get());
			(void)bindings.UpdateBoundDepthTarget(false);
			context->VSSetShader(nullptr, nullptr, 0);
			context->PSSetShader(nullptr, nullptr, 0);
			context->OMSetRenderTargets(0, nullptr, nullptr);
			bindings.boundVertexShader = nullptr;
			bindings.pixelShaderBound = false;
		}

		void CheckWorld() const
		{
			const auto& bindings = ScopedContextStateSwap::Bindings();
			CHECK(bindings.reverseTargetBound);
			CHECK(bindings.requestedState == requested);
			CHECK(bindings.boundState == reversed.get());
			CHECK(bindings.requestedStencilRef == kWorldStencil);
			CHECK(bindings.requestedViewportCount == 1);
			CHECK(bindings.requestedViewports[0] == kWorld);
			CHECK(bindings.mappedViewports[0] == kWorld);
			CHECK(bindings.boundVertexShader == vs.get());
			CHECK(bindings.pixelShaderBound);
			com_ptr<ID3D11DepthStencilView> view;
			context->OMGetRenderTargets(0, nullptr, view.put());
			CHECK(view == worldDepth);
			com_ptr<ID3D11DepthStencilState> depth;
			UINT stencil{};
			context->OMGetDepthStencilState(depth.put(), &stencil);
			CHECK(depth == reversed);
			CHECK(stencil == kWorldStencil);
			UINT count = 1;
			D3D11_VIEWPORT viewport{};
			context->RSGetViewports(&count, &viewport);
			CHECK(count == 1);
			CHECK(viewport == kWorld);
		}

		UINT DrawAtEqualDepth() const
		{
			const float black[4]{};
			context->ClearRenderTargetView(rtv.get(), black);
			context->ClearDepthStencilView(worldDepth.get(), D3D11_CLEAR_DEPTH, 0.5f, 0);
			context->Draw(3, 0);
			context->CopyResource(staging.get(), target.get());
			D3D11_MAPPED_SUBRESOURCE mapped{};
			REQUIRE(SUCCEEDED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)));
			UINT white = 0;
			for (UINT y = 0; y < kHeight; ++y) {
				const auto* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch);
				white += static_cast<UINT>(std::count(row, row + kWidth, UINT32_MAX));
			}
			context->Unmap(staging.get(), 0);
			return white;
		}
	};
}

TEST_CASE_METHOD(WorldDraw, "World bindings survive a particle water capture and depth target rebind", "[isolated-context]")
{
	BindWorld();
	SECTION("D3D11.1 state swap")
	{
		ScopedContextStateSwap swap(context.get(), isolated.get());
		REQUIRE(swap.Active());
		const auto& bindings = ScopedContextStateSwap::Bindings();
		CHECK_FALSE(bindings.reverseTargetBound);
		CHECK_FALSE(bindings.requestedState);
		CHECK(bindings.requestedViewportCount == 0);
		CHECK_FALSE(bindings.boundVertexShader);
		CHECK_FALSE(bindings.pixelShaderBound);
		CaptureWater();
	}
	SECTION("Explicit setter fallback")
	{
		ScopedContextStateSwap swap(Util::IsolatedContextState{});
		REQUIRE_FALSE(swap.Active());
		CheckWorld();
		CaptureWater();
		BindWorld();
	}
	SECTION("Swap without binding hooks")
	{
		ScopedContextStateSwap::TrackBindings(nullptr);
		const auto* world = &ScopedContextStateSwap::Bindings();
		ScopedContextStateSwap swap(context.get(), isolated.get());
		REQUIRE(swap.Active());
		CHECK(&ScopedContextStateSwap::Bindings() == world);
		context->RSSetViewports(1, &kCapture);
		context->OMSetDepthStencilState(capture.get(), 0);
	}
	CheckWorld();
	auto* view = rtv.get();
	context->OMSetRenderTargets(1, &view, worldDepth.get());
	auto& bindings = ScopedContextStateSwap::Bindings();
	CHECK_FALSE(bindings.UpdateBoundDepthTarget(true));
	CheckWorld();
	CHECK(DrawAtEqualDepth() == kWidth * kHeight);
}

TEST_CASE_METHOD(WorldDraw, "The equal-depth readback distinguishes strict depth and a clipped viewport", "[isolated-context]")
{
	BindWorld();
	context->OMSetDepthStencilState(reversedCapture.get(), 0);
	context->RSSetViewports(1, &kCapture);
	CHECK(DrawAtEqualDepth() == 0);
	context->OMSetDepthStencilState(reversed.get(), kWorldStencil);
	CHECK(DrawAtEqualDepth() == kCaptureSize * kCaptureSize);
}

TEST_CASE_METHOD(WorldDraw, "Isolated bindings preserve raster state and both viewport depth ranges", "[isolated-context]")
{
	auto& world = ScopedContextStateSwap::Bindings();
	CD3D11_RASTERIZER_DESC desc(D3D11_DEFAULT);
	desc.DepthBias = 1;
	REQUIRE(SUCCEEDED(device->CreateRasterizerState(&desc, world.requestedRasterState.put())));
	Util::SetResourceName(world.requestedRasterState.get(), "ContextSwapTest::RequestedRasterizer");
	desc.DepthBias = -1;
	com_ptr<ID3D11RasterizerState> mapped;
	REQUIRE(SUCCEEDED(device->CreateRasterizerState(&desc, mapped.put())));
	Util::SetResourceName(mapped.get(), "ContextSwapTest::MappedRasterizer");
	world.boundRasterState = mapped.get();
	world.lastClearedCubeFace = rtv.get();
	constexpr D3D11_VIEWPORT requestedViews[]{ kWorld, { 0, 0, kWidth, kHeight, 0, 0.25f } };
	world.SetViewports(2, requestedViews, true);
	context->RSSetState(mapped.get());
	context->RSSetViewports(world.requestedViewportCount, world.mappedViewports);
	{
		ScopedContextStateSwap swap(context.get(), isolated.get());
		auto& bindings = ScopedContextStateSwap::Bindings();
		REQUIRE(&bindings != &world);
		CHECK_FALSE(bindings.requestedRasterState);
		CHECK_FALSE(bindings.boundRasterState);
		CHECK_FALSE(bindings.lastClearedCubeFace);
		CHECK(bindings.UpdateBoundDepthTarget(true));
		CHECK_FALSE(bindings.UpdateBoundDepthTarget(true));
		CHECK(bindings.UpdateBoundDepthTarget(false));
		CaptureWater();
	}
	REQUIRE(&ScopedContextStateSwap::Bindings() == &world);
	CHECK(world.requestedRasterState);
	CHECK(world.boundRasterState == mapped.get());
	CHECK(world.lastClearedCubeFace == rtv.get());
	CHECK(world.requestedViewportCount == 2);
	CHECK(world.requestedViewports[1].MaxDepth == 0.25f);
	CHECK(world.mappedViewports[1].MinDepth == 0.75f);
	com_ptr<ID3D11RasterizerState> raster;
	context->RSGetState(raster.put());
	CHECK(raster == mapped);
	std::array<D3D11_VIEWPORT, 2> views{};
	UINT count = static_cast<UINT>(views.size());
	context->RSGetViewports(&count, views.data());
	CHECK(count == 2);
	CHECK(views[0] == kWorld);
	CHECK(views[1] == world.mappedViewports[1]);
}
