#include "RadialDepthCubemap.h"

#include "Globals.h"
#include "GpuPass.h"
#include "RE/M/Main.h"
#include "ScreenSpacePhysicalParticles.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/GeometryCapture.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace
{
	constexpr std::uint32_t kFaceCount = 6;
	constexpr std::uint32_t kDebugWidth = 512;
	constexpr std::uint32_t kDebugHeight = 384;
	constexpr std::uint32_t kComputeThreads = 8;
	constexpr std::size_t kMaximumCapturedGeometry = 65536;

}

namespace ScreenSpacePhysicalParticles
{
	RadialDepthCubemap& RadialDepthCubemap::GetSingleton() noexcept
	{
		static RadialDepthCubemap singleton;
		return singleton;
	}

	void RadialDepthCubemap::SetupResources()
	{
		const auto& settings = globals::features::screenSpacePhysicalParticles.settings;
		const auto requestedDimension = static_cast<std::uint32_t>(
			std::clamp(settings.radialDepthResolution, 128, 512));
		const auto requestedRange =
			std::clamp(settings.radialDepthRange, 512.0F, 8192.0F);
		if (dimension != requestedDimension) {
			dimension = requestedDimension;
			hardwareDepthTexture = nullptr;
			hardwareDepthDSV = nullptr;
			hardwareDepthArraySRV = nullptr;
			radialTexture = nullptr;
			radialCubeSRV = nullptr;
			radialArraySRV = nullptr;
			radialArrayUAV = nullptr;
			ready = false;
			lastCaptureFrame = std::numeric_limits<std::uint32_t>::max();
		}
		if (std::abs(range - requestedRange) > 0.01F) {
			range = requestedRange;
			ready = false;
			recaptureRequested = true;
		}

		auto* device = globals::d3d::device;
		if (!device || !globals::d3d::context)
			return;

		if (!hardwareDepthTexture) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = dimension;
			desc.Height = dimension;
			desc.MipLevels = 1;
			desc.ArraySize = kFaceCount;
			desc.Format = DXGI_FORMAT_R32_TYPELESS;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
			DX::ThrowIfFailed(device->CreateTexture2D(&desc, nullptr, hardwareDepthTexture.put()));
			Util::SetResourceName(hardwareDepthTexture.get(), "SSPP::RadialHardwareDepth");

			D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
			dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
			dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
			dsvDesc.Texture2DArray.MipSlice = 0;
			dsvDesc.Texture2DArray.FirstArraySlice = 0;
			dsvDesc.Texture2DArray.ArraySize = kFaceCount;
			DX::ThrowIfFailed(device->CreateDepthStencilView(
				hardwareDepthTexture.get(), &dsvDesc, hardwareDepthDSV.put()));
			Util::SetResourceName(hardwareDepthDSV.get(), "SSPP::RadialHardwareDepth DSV");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			srvDesc.Texture2DArray.MostDetailedMip = 0;
			srvDesc.Texture2DArray.MipLevels = 1;
			srvDesc.Texture2DArray.FirstArraySlice = 0;
			srvDesc.Texture2DArray.ArraySize = kFaceCount;
			DX::ThrowIfFailed(device->CreateShaderResourceView(
				hardwareDepthTexture.get(), &srvDesc, hardwareDepthArraySRV.put()));
			Util::SetResourceName(hardwareDepthArraySRV.get(), "SSPP::RadialHardwareDepth SRV");
		}

		if (!radialTexture) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = dimension;
			desc.Height = dimension;
			desc.MipLevels = 1;
			desc.ArraySize = kFaceCount;
			desc.Format = DXGI_FORMAT_R32_FLOAT;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			desc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
			DX::ThrowIfFailed(device->CreateTexture2D(&desc, nullptr, radialTexture.put()));
			Util::SetResourceName(radialTexture.get(), "SSPP::RadialDepthCubemap");

			D3D11_SHADER_RESOURCE_VIEW_DESC cubeSRVDesc{};
			cubeSRVDesc.Format = DXGI_FORMAT_R32_FLOAT;
			cubeSRVDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
			cubeSRVDesc.TextureCube.MostDetailedMip = 0;
			cubeSRVDesc.TextureCube.MipLevels = 1;
			DX::ThrowIfFailed(device->CreateShaderResourceView(
				radialTexture.get(), &cubeSRVDesc, radialCubeSRV.put()));
			Util::SetResourceName(radialCubeSRV.get(), "SSPP::RadialDepthCubemap Cube SRV");

			D3D11_SHADER_RESOURCE_VIEW_DESC arraySRVDesc{};
			arraySRVDesc.Format = DXGI_FORMAT_R32_FLOAT;
			arraySRVDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			arraySRVDesc.Texture2DArray.MostDetailedMip = 0;
			arraySRVDesc.Texture2DArray.MipLevels = 1;
			arraySRVDesc.Texture2DArray.FirstArraySlice = 0;
			arraySRVDesc.Texture2DArray.ArraySize = kFaceCount;
			DX::ThrowIfFailed(device->CreateShaderResourceView(
				radialTexture.get(), &arraySRVDesc, radialArraySRV.put()));
			Util::SetResourceName(radialArraySRV.get(), "SSPP::RadialDepthCubemap Array SRV");

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = DXGI_FORMAT_R32_FLOAT;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.MipSlice = 0;
			uavDesc.Texture2DArray.FirstArraySlice = 0;
			uavDesc.Texture2DArray.ArraySize = kFaceCount;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(
				radialTexture.get(), &uavDesc, radialArrayUAV.put()));
			Util::SetResourceName(radialArrayUAV.get(), "SSPP::RadialDepthCubemap UAV");
		}

		if (!debugTexture) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = kDebugWidth;
			desc.Height = kDebugHeight;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			DX::ThrowIfFailed(device->CreateTexture2D(&desc, nullptr, debugTexture.put()));
			DX::ThrowIfFailed(device->CreateShaderResourceView(
				debugTexture.get(), nullptr, debugSRV.put()));
			Util::SetResourceName(debugSRV.get(), "SSPP::RadialDepthDebug SRV");
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(
				debugTexture.get(), nullptr, debugUAV.put()));
			Util::SetResourceName(debugUAV.get(), "SSPP::RadialDepthDebug UAV");
			Util::SetResourceName(debugTexture.get(), "SSPP::RadialDepthDebug");
		}

		if (!captureDepthState) {
			D3D11_DEPTH_STENCIL_DESC desc{};
			desc.DepthEnable = true;
			desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
			desc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
			DX::ThrowIfFailed(device->CreateDepthStencilState(&desc, captureDepthState.put()));
			Util::SetResourceName(captureDepthState.get(), "SSPP::RadialDepthState");
		}

		if (!captureRasterizerState) {
			D3D11_RASTERIZER_DESC desc{};
			desc.FillMode = D3D11_FILL_SOLID;
			desc.CullMode = D3D11_CULL_NONE;
			desc.DepthClipEnable = true;
			DX::ThrowIfFailed(device->CreateRasterizerState(&desc, captureRasterizerState.put()));
			Util::SetResourceName(captureRasterizerState.get(), "SSPP::RadialRasterizer");
		}

		if (!captureCB)
			captureCB = std::make_unique<ConstantBuffer>(
				ConstantBufferDesc<CaptureCB>(), "SSPP::RadialCaptureCB");
		if (!debugCB)
			debugCB = std::make_unique<ConstantBuffer>(
				ConstantBufferDesc<DebugCB>(), "SSPP::RadialDebugCB");
		EnsureShaders();
	}

	void RadialDepthCubemap::EnsureShaders()
	{
		auto* device = globals::d3d::device;
		if (!device)
			return;
		constexpr auto capturePath = L"Data\\Shaders\\ScreenSpacePhysicalParticles\\RadialDepthCapture.hlsl";
		if (!captureVS)
			captureVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(capturePath, {}, "vs_5_0", "main", captureVSBlob.put())));
		if (!captureGS)
			captureGS.attach(static_cast<ID3D11GeometryShader*>(Util::CompileShader(capturePath, { { "GSHADER", "" } }, "gs_5_0")));
		if (!depthToRadialCS)
			depthToRadialCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(capturePath, { { "CONVERTCS", "" } }, "cs_5_0")));
		if (!debugCS) {
			debugCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
				L"Data\\Shaders\\ScreenSpacePhysicalParticles\\RadialDepthDebugCS.hlsl",
				{},
				"cs_5_0",
				"Main")));
		}
	}

	bool RadialDepthCubemap::DrawGeometry(RE::BSGeometry* a_geometry)
	{
		const auto draw = Utils::PrepareCaptureDraw(a_geometry, inputLayouts, captureVSBlob.get());
		if (!draw)
			return false;

		CaptureCB constants{};
		const auto rows = Utils::CaptureWorldRows(a_geometry->world, { origin.x, origin.y, origin.z });
		constants.worldRow0 = rows[0];
		constants.worldRow1 = rows[1];
		constants.worldRow2 = rows[2];
		constants.nearPlane = kNearPlane;
		constants.farPlane = range;
		captureCB->Update(constants);

		auto* context = globals::d3d::context;
		ID3D11Buffer* constantsBuffer = captureCB->CB();
		context->VSSetConstantBuffers(0, 1, &constantsBuffer);
		context->GSSetConstantBuffers(0, 1, &constantsBuffer);
		Utils::IssueCaptureDraw(context, *draw);
		return true;
	}

	bool RadialDepthCubemap::CollectCaptureCandidates(
		bool a_interior,
		RE::TESWorldSpace* a_worldspace,
		bool& a_captureTruncated)
	{
		auto& candidates = candidateScratch;
		auto& seen = seenScratch;
		candidates.clear();
		seen.clear();
		candidates.reserve(4096);
		seen.reserve(8192);
		const auto collectCandidate = [&](
										  RE::BSGeometry* a_geometry) {
			if (!a_geometry) {
				return RE::BSVisit::BSVisitControl::kContinue;
			}

			const auto& bound = a_geometry->worldBound;
			const float radius = std::max(std::abs(bound.radius), 0.0F);
			if (!std::isfinite(bound.center.x) || !std::isfinite(bound.center.y) ||
				!std::isfinite(bound.center.z) || !std::isfinite(radius)) {
				return RE::BSVisit::BSVisitControl::kContinue;
			}
			const float deltaX = bound.center.x - origin.x;
			const float deltaY = bound.center.y - origin.y;
			const float deltaZ = bound.center.z - origin.z;
			const float maximumCenterDistance = range + radius;
			if (deltaX * deltaX + deltaY * deltaY + deltaZ * deltaZ >
				maximumCenterDistance * maximumCenterDistance) {
				return RE::BSVisit::BSVisitControl::kContinue;
			}
			if (seen.contains(a_geometry) || !Utils::IsPositionOnlyCaptureGeometry(a_geometry))
				return RE::BSVisit::BSVisitControl::kContinue;
			if (candidates.size() >= kMaximumCapturedGeometry) {
				a_captureTruncated = true;
				return RE::BSVisit::BSVisitControl::kContinue;
			}
			seen.insert(a_geometry);
			candidates.emplace_back(a_geometry);
			return RE::BSVisit::BSVisitControl::kContinue;
		};

		auto* worldRoot = RE::Main::WorldRootNode();
		if (!worldRoot) {
			ready = false;
			logger::warn("[SSPP] Radial capture skipped: world root unavailable");
			return false;
		}
		{
			CS_GPU_PASS("SSPP::RadialDepthPreparation");
			Utils::TraverseCaptureGeometries(worldRoot, collectCandidate);
			if (!a_interior && globals::game::tes->gridCells) {
				auto* grid = globals::game::tes->gridCells;
				for (std::uint32_t x = 0; x < grid->length; ++x) {
					for (std::uint32_t y = 0; y < grid->length; ++y) {
						auto* loadedCell = grid->GetCell(x, y);
						if (!loadedCell || !loadedCell->IsAttached())
							continue;
						auto& data = loadedCell->GetRuntimeData();
						if (data.worldSpace != a_worldspace || !data.cellLand || !data.cellLand->loadedData)
							continue;
						for (auto* mesh : data.cellLand->loadedData->mesh)
							Utils::TraverseCaptureGeometries(mesh, collectCandidate);
					}
				}
			}
		}
		return true;
	}

	void RadialDepthCubemap::RenderDepthFaces(ID3D11DeviceContext* a_context)
	{
		CS_GPU_PASS("SSPP::RadialDepthCapture");
		a_context->HSSetShader(nullptr, nullptr, 0);
		a_context->DSSetShader(nullptr, nullptr, 0);
		ID3D11ShaderResourceView* nullSRVs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
		a_context->VSSetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, nullSRVs);
		a_context->PSSetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, nullSRVs);
		a_context->CSSetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, nullSRVs);

		const D3D11_VIEWPORT viewport{
			0.0F,
			0.0F,
			static_cast<float>(dimension),
			static_cast<float>(dimension),
			0.0F,
			1.0F
		};
		a_context->RSSetViewports(1, &viewport);
		a_context->RSSetState(captureRasterizerState.get());
		a_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFU);
		a_context->OMSetDepthStencilState(captureDepthState.get(), 0U);
		a_context->OMSetRenderTargets(0, nullptr, hardwareDepthDSV.get());
		a_context->ClearDepthStencilView(
			hardwareDepthDSV.get(), D3D11_CLEAR_DEPTH, 1.0F, 0U);
		a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		a_context->VSSetShader(captureVS.get(), nullptr, 0);
		a_context->GSSetShader(captureGS.get(), nullptr, 0);
		a_context->PSSetShader(nullptr, nullptr, 0);

		capturedGeometryCount = 0;
		capturedTerrainCount = 0;
		capturedStaticCount = 0;
		for (const auto& candidate : candidateScratch) {
			if (!DrawGeometry(candidate.get()))
				continue;
			++capturedGeometryCount;
			const auto& flags = candidate->GetGeometryRuntimeData().shaderProperty->flags;
			flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape) ?
				++capturedTerrainCount :
				++capturedStaticCount;
		}
		candidateScratch.clear();
		seenScratch.clear();
	}

	void RadialDepthCubemap::Capture(bool a_captureAllowed)
	{
		CS_GPU_PASS("SSPP::RadialCapturePreparation");
		SetupResources();
		if (!hardwareDepthDSV || !hardwareDepthArraySRV || !radialCubeSRV ||
			!radialArrayUAV || !captureVS || !captureGS || !depthToRadialCS ||
			!captureCB || !captureDepthState || !captureRasterizerState ||
			!globals::game::tes || !globals::state) {
			return;
		}

		const auto& settings = globals::features::screenSpacePhysicalParticles.settings;
		auto* player = globals::game::player;
		auto* cell = player ? player->GetParentCell() : nullptr;
		if (!player || !cell)
			return;
		const auto frame = globals::state->frameCount;
		if (lastEvaluatedFrame == frame)
			return;
		lastEvaluatedFrame = frame;

		auto* worldspace = cell->GetRuntimeData().worldSpace;
		const auto worldspaceKey = worldspace ? worldspace->GetFormID() : 0U;
		const auto cellKey = cell->GetFormID();
		const bool interior = cell->IsInteriorCell();
		const bool contextChanged = !hasCaptureContext || worldspaceKey != lastWorldspaceKey ||
		                            cellKey != lastCellKey || interior != lastInterior;
		const auto refreshFrames = static_cast<std::uint32_t>(
			std::clamp(settings.radialDepthRefreshFrames, 1, 300));
		if (contextChanged)
			ready = false;
		if (!a_captureAllowed)
			return;
		const bool manualRecapture = recaptureRequested;
		const bool captureDue = manualRecapture || contextChanged ||
		                        lastCaptureFrame == std::numeric_limits<std::uint32_t>::max() ||
		                        frame - lastCaptureFrame >= refreshFrames;
		if (!captureDue)
			return;
		recaptureRequested = false;

		const auto position = player->GetPosition();
		captureActorPosition = float3{ position.x, position.y, position.z };
		const auto& renderCameraPosition = globals::game::frameBufferCached.GetCameraPosAdjust();
		if (!std::isfinite(renderCameraPosition.x) ||
			!std::isfinite(renderCameraPosition.y) ||
			!std::isfinite(renderCameraPosition.z)) {
			return;
		}
		origin = float3{
			renderCameraPosition.x,
			renderCameraPosition.y,
			renderCameraPosition.z
		};

		bool captureTruncated = false;
		if (!CollectCaptureCandidates(interior, worldspace, captureTruncated))
			return;

		auto* context = globals::d3d::context;
		RenderDepthFaces(context);

		context->OMSetRenderTargets(0, nullptr, nullptr);
		context->GSSetShader(nullptr, nullptr, 0);
		CaptureCB conversionConstants{};
		conversionConstants.nearPlane = kNearPlane;
		conversionConstants.farPlane = range;
		captureCB->Update(conversionConstants);
		ID3D11Buffer* constantsBuffer = captureCB->CB();
		ID3D11ShaderResourceView* depthSource = hardwareDepthArraySRV.get();
		ID3D11UnorderedAccessView* radialOutput = radialArrayUAV.get();
		context->CSSetConstantBuffers(0, 1, &constantsBuffer);
		context->CSSetShaderResources(0, 1, &depthSource);
		context->CSSetUnorderedAccessViews(0, 1, &radialOutput, nullptr);
		context->CSSetShader(depthToRadialCS.get(), nullptr, 0);
		{
			CS_GPU_PASS("SSPP::RadialDepthConvert");
			context->Dispatch(
				(dimension + kComputeThreads - 1) / kComputeThreads,
				(dimension + kComputeThreads - 1) / kComputeThreads,
				kFaceCount);
		}

		ID3D11ShaderResourceView* nullSRV{};
		ID3D11UnorderedAccessView* nullUAV{};
		context->CSSetShaderResources(0, 1, &nullSRV);
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		context->OMSetRenderTargets(0, nullptr, nullptr);

		ready = capturedGeometryCount > 0;
		lastCaptureFrame = frame;
		lastWorldspaceKey = worldspaceKey;
		lastCellKey = cellKey;
		lastInterior = interior;
		hasCaptureContext = true;
		++capturedFrames;
		if (capturedFrames == 1 || contextChanged || manualRecapture || capturedFrames % 600 == 0) {
			logger::info(
				"[SSPP] Radial depth capture: ready={} dimension={} range={:.0f} actor=({:.0f}, {:.0f}, {:.0f}) origin=({:.0f}, {:.0f}, {:.0f}) terrain={} static={}{}",
				ready,
				dimension,
				range,
				captureActorPosition.x,
				captureActorPosition.y,
				captureActorPosition.z,
				origin.x,
				origin.y,
				origin.z,
				capturedTerrainCount,
				capturedStaticCount,
				captureTruncated ? " truncated" : "");
		}
	}

	void RadialDepthCubemap::UpdateDebug(bool a_enabled)
	{
		if (!a_enabled)
			return;
		SetupResources();
		EnsureShaders();
		if (!debugUAV)
			return;
		auto* context = globals::d3d::context;
		const float clear[4]{};
		if (!ready || !radialArraySRV || !debugCS || !debugCB) {
			context->ClearUnorderedAccessViewFloat(debugUAV.get(), clear);
			return;
		}

		debugCB->Update(DebugCB{ range, {} });
		ID3D11Buffer* constantsBuffer = debugCB->CB();
		ID3D11ShaderResourceView* source = radialArraySRV.get();
		ID3D11UnorderedAccessView* output = debugUAV.get();
		context->CSSetConstantBuffers(0, 1, &constantsBuffer);
		context->CSSetShaderResources(0, 1, &source);
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->CSSetShader(debugCS.get(), nullptr, 0);
		{
			CS_GPU_PASS("SSPP::RadialDepthDebug");
			context->Dispatch(
				(kDebugWidth + kComputeThreads - 1) / kComputeThreads,
				(kDebugHeight + kComputeThreads - 1) / kComputeThreads,
				1);
		}

		ID3D11ShaderResourceView* nullSRV{};
		ID3D11UnorderedAccessView* nullUAV{};
		ID3D11Buffer* nullCB{};
		context->CSSetShaderResources(0, 1, &nullSRV);
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		context->CSSetConstantBuffers(0, 1, &nullCB);
		context->CSSetShader(nullptr, nullptr, 0);
	}

	void RadialDepthCubemap::Reset() noexcept
	{
		origin = float3{};
		captureActorPosition = float3{};
		capturedGeometryCount = 0;
		capturedTerrainCount = 0;
		capturedStaticCount = 0;
		capturedFrames = 0;
		lastCaptureFrame = std::numeric_limits<std::uint32_t>::max();
		lastEvaluatedFrame = std::numeric_limits<std::uint32_t>::max();
		lastWorldspaceKey = 0;
		lastCellKey = 0;
		lastInterior = false;
		hasCaptureContext = false;
		recaptureRequested = false;
		ready = false;
	}

	void RadialDepthCubemap::ClearShaderCache()
	{
		captureVS = nullptr;
		captureGS = nullptr;
		depthToRadialCS = nullptr;
		debugCS = nullptr;
		captureVSBlob = nullptr;
		inputLayouts.Clear();
		ready = false;
		recaptureRequested = true;
		logger::info("[SSPP] Released radial depth shaders for cache refresh");
	}
}
