#include "OrthographicHeightField.h"

#include "Feature.h"
#include "Globals.h"
#include "GpuPass.h"
#include "ScreenSpacePhysicalParticles.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/GeometryCapture.h"
#include "Utils/MathUtils.h"

#include "RE/M/Main.h"
#include "RE/S/SceneGraph.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_set>
#include <vector>

namespace
{
	constexpr std::uint32_t kDebugThreads = 8;
	constexpr std::uint32_t kMinimumBandCaptureFrames = 10;
	constexpr std::size_t kMaximumCapturedGeometry = 65536;
	constexpr std::size_t kMaximumSnapshottedWaterBounds = 8192;
	constexpr float kMaximumValidWaterHeight = 1000000.0F;

	bool IsValidWaterHeight(float a_height) noexcept
	{
		return std::isfinite(a_height) &&
		       std::abs(a_height) < kMaximumValidWaterHeight;
	}

	bool TryGetWaterPlaneHeight(
		const RE::NiPlane& a_plane,
		float a_worldX,
		float a_worldY,
		float& a_height) noexcept
	{
		if (!std::isfinite(a_plane.normal.x) || !std::isfinite(a_plane.normal.y) ||
			!std::isfinite(a_plane.normal.z) || !std::isfinite(a_plane.constant) ||
			std::abs(a_plane.normal.z) < Util::kMinimumPlaneNormalComponent) {
			return false;
		}
		a_height =
			(a_plane.constant - a_plane.normal.x * a_worldX - a_plane.normal.y * a_worldY) /
			a_plane.normal.z;
		return IsValidWaterHeight(a_height);
	}

	bool OverlapsCapture(
		const RE::NiBound& a_bound,
		float2 a_center,
		float a_halfExtent,
		float a_topZ,
		float a_bottomZ) noexcept
	{
		const auto radius = std::max(std::abs(a_bound.radius), 0.0F);
		return Util::IsFinite(a_bound.center) && std::isfinite(radius) &&
		       a_bound.center.z - radius <= a_topZ && a_bound.center.z + radius >= a_bottomZ &&
		       a_bound.center.x + radius >= a_center.x - a_halfExtent &&
		       a_bound.center.x - radius <= a_center.x + a_halfExtent &&
		       a_bound.center.y + radius >= a_center.y - a_halfExtent &&
		       a_bound.center.y - radius <= a_center.y + a_halfExtent;
	}
}

namespace ScreenSpacePhysicalParticles
{
	OrthographicHeightField& OrthographicHeightField::GetSingleton() noexcept
	{
		static OrthographicHeightField singleton;
		return singleton;
	}

	void OrthographicHeightField::QueueWaterSystemSnapshot()
	{
		const auto generation = waterSnapshotGeneration.load(std::memory_order_acquire);
		const auto taskToken = generation + 1;
		std::uint64_t expected{};
		if (!waterSnapshotTaskToken.compare_exchange_strong(
				expected, taskToken, std::memory_order_acq_rel, std::memory_order_relaxed)) {
			return;
		}

		if (auto* taskInterface = SKSE::GetTaskInterface()) {
			taskInterface->AddTask([this, generation]() {
				BuildWaterSystemSnapshot(generation);
			});
		} else {
			std::uint64_t expectedToken = taskToken;
			static_cast<void>(waterSnapshotTaskToken.compare_exchange_strong(
				expectedToken, 0, std::memory_order_acq_rel, std::memory_order_relaxed));
		}
	}

	void OrthographicHeightField::BuildWaterSystemSnapshot(std::uint64_t a_generation)
	{
		struct BoundedWaterSource
		{
			RE::NiPlane plane{};
			RE::NiPoint3 center{};
			RE::NiPoint3 size{};
			bool defaultDisplacement{};
		};

		if (a_generation != waterSnapshotGeneration.load(std::memory_order_acquire))
			return;

		auto snapshot = std::make_shared<WaterSystemSnapshot>();
		auto* player = globals::game::player;
		auto* cell = player ? player->GetParentCell() : nullptr;
		if (cell) {
			auto* worldspace = cell->GetRuntimeData().worldSpace;
			snapshot->worldspaceKey = worldspace ? worldspace->GetFormID() : 0U;
			snapshot->cellKey = cell->GetFormID();
			snapshot->interior = cell->IsInteriorCell();

			if (auto* waterSystem = RE::TESWaterSystem::GetSingleton()) {
				thread_local std::vector<BoundedWaterSource> sources;
				sources.clear();
				if (sources.capacity() < kMaximumSnapshottedWaterBounds)
					sources.reserve(kMaximumSnapshottedWaterBounds);
				RE::TESWorldSpace* systemWorldspace{};
				{
					const RE::BSSpinLockGuard guard(waterSystem->lock);
					systemWorldspace = waterSystem->worldSpace;
					const auto* defaultDisplacement = waterSystem->defaultDisplacementWaterObject.get();
					for (const auto& waterObject : waterSystem->waterObjects) {
						if (!waterObject)
							continue;
						const bool isDefaultDisplacement = waterObject->shape &&
						                                   waterObject->shape.get() == defaultDisplacement;
						for (const auto& bound : waterObject->multiBounds) {
							if (sources.size() >= kMaximumSnapshottedWaterBounds)
								break;
							if (bound) {
								sources.push_back({ waterObject->plane,
									bound->center,
									bound->size,
									isDefaultDisplacement });
							}
						}
						if (sources.size() >= kMaximumSnapshottedWaterBounds)
							break;
					}
				}

				const bool matchingWorld = snapshot->interior || !worldspace || !systemWorldspace ||
				                           systemWorldspace == worldspace;
				if (matchingWorld) {
					const auto playerPosition = player->GetPosition();
					std::int32_t centerCellX{};
					std::int32_t centerCellY{};
					if (!snapshot->interior) {
						if (const auto* coordinates = cell->GetCoordinates()) {
							centerCellX = coordinates->cellX;
							centerCellY = coordinates->cellY;
						} else {
							Util::WorldToCell(playerPosition, centerCellX, centerCellY);
						}
					}
					const float2 snapshotCenter = snapshot->interior ?
					                                  float2{ playerPosition.x, playerPosition.y } :
					                                  float2{
														  (static_cast<float>(centerCellX) + 0.5F) * kExteriorCellWidth,
														  (static_cast<float>(centerCellY) + 0.5F) * kExteriorCellWidth
													  };
					const float snapshotHalfExtent = kExteriorHalfExtent;
					snapshot->surfaces.reserve(std::min<std::size_t>(
						sources.size(), kMaximumWaterSurfaces));

					for (const auto& source : sources) {
						if (!snapshot->interior && source.defaultDisplacement)
							continue;
						const auto halfWidth = std::abs(source.size.x);
						const auto halfHeight = std::abs(source.size.y);
						if (!std::isfinite(source.center.x) || !std::isfinite(source.center.y) ||
							!std::isfinite(source.size.x) || !std::isfinite(source.size.y) ||
							!std::isfinite(source.size.z) || halfWidth <= 0.01F ||
							halfHeight <= 0.01F || std::abs(source.size.z) > 10.0F) {
							continue;
						}
						if (!snapshot->interior &&
							(halfWidth > kExteriorCellWidth * 0.5F ||
								halfHeight > kExteriorCellWidth * 0.5F ||
								std::abs(source.plane.normal.z) < 0.999F)) {
							continue;
						}

						float surfaceHeight{};
						if (!TryGetWaterPlaneHeight(
								source.plane, source.center.x, source.center.y, surfaceHeight)) {
							continue;
						}
						const float minimumX = std::max(
							source.center.x - halfWidth, snapshotCenter.x - snapshotHalfExtent);
						const float minimumY = std::max(
							source.center.y - halfHeight, snapshotCenter.y - snapshotHalfExtent);
						const float maximumX = std::min(
							source.center.x + halfWidth, snapshotCenter.x + snapshotHalfExtent);
						const float maximumY = std::min(
							source.center.y + halfHeight, snapshotCenter.y + snapshotHalfExtent);
						if (minimumX < maximumX && minimumY < maximumY) {
							snapshot->surfaces.push_back({ { minimumX, minimumY },
								{ maximumX, maximumY },
								surfaceHeight,
								{} });
						}
					}
				}
			}
		}

		if (a_generation != waterSnapshotGeneration.load(std::memory_order_acquire))
			return;
		snapshot->generation = a_generation;
		snapshot->revision = waterSnapshotSequence.fetch_add(1, std::memory_order_relaxed) + 1;
		waterSystemSnapshot.store(std::move(snapshot), std::memory_order_release);
		std::uint64_t expectedToken = a_generation + 1;
		static_cast<void>(waterSnapshotTaskToken.compare_exchange_strong(
			expectedToken, 0, std::memory_order_acq_rel, std::memory_order_relaxed));
	}

	std::uint32_t OrthographicHeightField::RequestedDimension() noexcept
	{
		return static_cast<std::uint32_t>(std::clamp(
			globals::features::screenSpacePhysicalParticles.settings.orthographicResolution, SettingsLimits::kHeightResolutionMin, SettingsLimits::kHeightResolutionMax));
	}

	float OrthographicHeightField::NextCaptureReach() noexcept
	{
		const auto requestedDimension = RequestedDimension();
		return static_cast<float>(requestedDimension) * kSolidWorldUnitsPerTexel * 0.5F - CenterStep(requestedDimension);
	}

	void OrthographicHeightField::SetupResources()
	{
		const auto requestedDimension = RequestedDimension();
		if (dimension != requestedDimension) {
			dimension = requestedDimension;
			heightTexture = nullptr;
			heightRTV = nullptr;
			heightSRV = nullptr;
			heightUAV = occlusionUAV = terrainHeightUAV = nullptr;
			scratchHeight = scratchOcclusion = scratchTerrain = nullptr;
			scratchHeightRTV = scratchOcclusionRTV = scratchTerrainRTV = nullptr;
			scratchHeightSRV = scratchOcclusionSRV = scratchTerrainSRV = nullptr;
			scratchHeightUAV = scratchOcclusionUAV = scratchTerrainUAV = nullptr;
			baseHeightTexture = nullptr;
			baseHeightSRV = nullptr;
			terrainHeightTexture = nullptr;
			terrainHeightRTV = nullptr;
			terrainHeightSRV = nullptr;
			occlusionTexture = nullptr;
			occlusionRTV = nullptr;
			occlusionSRV = nullptr;
			occlusionDebugTexture = nullptr;
			occlusionDebugUAV = nullptr;
			occlusionDebugSRV = nullptr;
			debugTexture = nullptr;
			debugUAV = nullptr;
			debugSRV = nullptr;
			heightOverlayApplied = false;
			ready = false;
		}
		if (heightTexture && heightRTV && heightSRV && baseHeightTexture && baseHeightSRV &&
			terrainHeightTexture && terrainHeightRTV && terrainHeightSRV && terrainHeightUAV &&
			scratchTerrain && scratchTerrainUAV &&
			occlusionTexture && occlusionRTV && occlusionSRV && occlusionDebugSRV && debugTexture && debugUAV && debugSRV &&
			waterHeightTexture && waterHeightRTV && waterHeightSRV &&
			waterTerrainDepthTexture && waterTerrainDepthDSV &&
			waterDebugTexture && waterDebugUAV && waterDebugSRV &&
			waterSurfaceBuffer && waterSurfaceSRV && captureCB && debugCB &&
			maxBlendState && waterDepthState && rasterizerState) {
			EnsureShaders();
			return;
		}

		auto* device = globals::d3d::device;
		if (!device || !globals::d3d::context)
			return;
		UINT formatSupport{};
		if (FAILED(device->CheckFormatSupport(DXGI_FORMAT_R32_FLOAT, &formatSupport)) ||
			(formatSupport & (D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_BLENDABLE)) !=
				(D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_BLENDABLE)) {
			logger::critical("[SSPP] R32_FLOAT render-target MAX blending is unavailable; orthographic height capture is disabled");
			return;
		}

		SetupSolidHeightResources(device);
		if (waterHeightTexture && waterHeightRTV && waterHeightSRV &&
			waterTerrainDepthTexture && waterTerrainDepthDSV &&
			debugTexture && debugUAV && debugSRV && occlusionDebugSRV && waterDebugTexture && waterDebugUAV && waterDebugSRV &&
			waterSurfaceBuffer && waterSurfaceSRV && captureCB && debugCB && maxBlendState &&
			waterDepthState && rasterizerState) {
			EnsureShaders();
			return;
		}

		SetupWaterResources(device);
		SetupDebugResources(device);
		if (waterSurfaceBuffer && waterSurfaceSRV && captureCB && debugCB && maxBlendState &&
			waterDepthState && rasterizerState) {
			EnsureShaders();
			return;
		}

		SetupCapturePipelineResources(device);
		EnsureShaders();
	}

	void OrthographicHeightField::SetupSolidHeightResources(ID3D11Device* a_device)
	{
		D3D11_TEXTURE2D_DESC heightDesc{};
		heightDesc.Width = dimension;
		heightDesc.Height = dimension;
		heightDesc.MipLevels = 1;
		heightDesc.ArraySize = 1;
		heightDesc.Format = DXGI_FORMAT_R32_FLOAT;
		heightDesc.SampleDesc.Count = 1;
		heightDesc.Usage = D3D11_USAGE_DEFAULT;
		heightDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		if (!heightTexture) {
			DX::ThrowIfFailed(a_device->CreateTexture2D(&heightDesc, nullptr, heightTexture.put()));
			DX::ThrowIfFailed(a_device->CreateRenderTargetView(heightTexture.get(), nullptr, heightRTV.put()));
			Util::SetResourceName(heightRTV.get(), "SSPP::OrthographicHeightField RTV");
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(heightTexture.get(), nullptr, heightSRV.put()));
			Util::SetResourceName(heightSRV.get(), "SSPP::OrthographicHeightField SRV");
			DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(heightTexture.get(), nullptr, heightUAV.put()));
			Util::SetResourceName(heightUAV.get(), "SSPP::OrthographicHeightField UAV");
			Util::SetResourceName(heightTexture.get(), "SSPP::OrthographicHeightField");
		}
		if (!occlusionTexture) {
			DX::ThrowIfFailed(a_device->CreateTexture2D(&heightDesc, nullptr, occlusionTexture.put()));
			DX::ThrowIfFailed(a_device->CreateRenderTargetView(occlusionTexture.get(), nullptr, occlusionRTV.put()));
			Util::SetResourceName(occlusionRTV.get(), "SSPP::OrthographicOcclusionField RTV");
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(occlusionTexture.get(), nullptr, occlusionSRV.put()));
			Util::SetResourceName(occlusionSRV.get(), "SSPP::OrthographicOcclusionField SRV");
			DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(occlusionTexture.get(), nullptr, occlusionUAV.put()));
			Util::SetResourceName(occlusionUAV.get(), "SSPP::OrthographicOcclusionField UAV");
			Util::SetResourceName(occlusionTexture.get(), "SSPP::OrthographicOcclusionField");
		}
		if (!scratchHeight) {
			DX::ThrowIfFailed(a_device->CreateTexture2D(&heightDesc, nullptr, scratchHeight.put()));
			Util::SetResourceName(scratchHeight.get(), "SSPP::OrthographicHeightScratch");
			DX::ThrowIfFailed(a_device->CreateRenderTargetView(scratchHeight.get(), nullptr, scratchHeightRTV.put()));
			Util::SetResourceName(scratchHeightRTV.get(), "SSPP::OrthographicHeightScratch RTV");
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(scratchHeight.get(), nullptr, scratchHeightSRV.put()));
			Util::SetResourceName(scratchHeightSRV.get(), "SSPP::OrthographicHeightScratch SRV");
			DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(scratchHeight.get(), nullptr, scratchHeightUAV.put()));
			Util::SetResourceName(scratchHeightUAV.get(), "SSPP::OrthographicHeightScratch UAV");
			DX::ThrowIfFailed(a_device->CreateTexture2D(&heightDesc, nullptr, scratchOcclusion.put()));
			Util::SetResourceName(scratchOcclusion.get(), "SSPP::OrthographicOcclusionScratch");
			DX::ThrowIfFailed(a_device->CreateRenderTargetView(scratchOcclusion.get(), nullptr, scratchOcclusionRTV.put()));
			Util::SetResourceName(scratchOcclusionRTV.get(), "SSPP::OrthographicOcclusionScratch RTV");
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(scratchOcclusion.get(), nullptr, scratchOcclusionSRV.put()));
			Util::SetResourceName(scratchOcclusionSRV.get(), "SSPP::OrthographicOcclusionScratch SRV");
			DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(scratchOcclusion.get(), nullptr, scratchOcclusionUAV.put()));
			Util::SetResourceName(scratchOcclusionUAV.get(), "SSPP::OrthographicOcclusionScratch UAV");
		}
		if (!baseHeightTexture) {
			D3D11_TEXTURE2D_DESC baseDesc = heightDesc;
			baseDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			DX::ThrowIfFailed(a_device->CreateTexture2D(&baseDesc, nullptr, baseHeightTexture.put()));
			Util::SetResourceName(baseHeightTexture.get(), "SSPP::OrthographicBaseHeightField");
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(baseHeightTexture.get(), nullptr, baseHeightSRV.put()));
			Util::SetResourceName(baseHeightSRV.get(), "SSPP::OrthographicBaseHeightField SRV");
		}
		const auto createFieldQuartet = [&](
											winrt::com_ptr<ID3D11Texture2D>& a_tex,
											winrt::com_ptr<ID3D11RenderTargetView>& a_rtv,
											winrt::com_ptr<ID3D11ShaderResourceView>& a_srv,
											winrt::com_ptr<ID3D11UnorderedAccessView>& a_uav,
											const char* a_name) {
			if (a_tex)
				return;
			DX::ThrowIfFailed(a_device->CreateTexture2D(&heightDesc, nullptr, a_tex.put()));
			Util::SetResourceName(a_tex.get(), "%s", a_name);
			DX::ThrowIfFailed(a_device->CreateRenderTargetView(a_tex.get(), nullptr, a_rtv.put()));
			Util::SetResourceName(a_rtv.get(), "%s RTV", a_name);
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(a_tex.get(), nullptr, a_srv.put()));
			Util::SetResourceName(a_srv.get(), "%s SRV", a_name);
			DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(a_tex.get(), nullptr, a_uav.put()));
			Util::SetResourceName(a_uav.get(), "%s UAV", a_name);
		};
		createFieldQuartet(terrainHeightTexture, terrainHeightRTV, terrainHeightSRV, terrainHeightUAV, "SSPP::OrthographicTerrainHeightField");
		createFieldQuartet(scratchTerrain, scratchTerrainRTV, scratchTerrainSRV, scratchTerrainUAV, "SSPP::OrthographicTerrainScratch");
		if (!updateCB)
			updateCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<OrthographicHeightUpdate>(), "SSPP::HeightUpdateCB");
	}

	void OrthographicHeightField::SetupWaterResources(ID3D11Device* a_device)
	{
		if (!waterHeightTexture) {
			D3D11_TEXTURE2D_DESC waterHeightDesc{};
			waterHeightDesc.Width = kWaterDimension;
			waterHeightDesc.Height = kWaterDimension;
			waterHeightDesc.MipLevels = 1;
			waterHeightDesc.ArraySize = 1;
			waterHeightDesc.Format = DXGI_FORMAT_R32_FLOAT;
			waterHeightDesc.SampleDesc.Count = 1;
			waterHeightDesc.Usage = D3D11_USAGE_DEFAULT;
			waterHeightDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			DX::ThrowIfFailed(a_device->CreateTexture2D(&waterHeightDesc, nullptr, waterHeightTexture.put()));
			DX::ThrowIfFailed(a_device->CreateRenderTargetView(waterHeightTexture.get(), nullptr, waterHeightRTV.put()));
			Util::SetResourceName(waterHeightRTV.get(), "SSPP::OrthographicWaterHeightField RTV");
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(waterHeightTexture.get(), nullptr, waterHeightSRV.put()));
			Util::SetResourceName(waterHeightSRV.get(), "SSPP::OrthographicWaterHeightField SRV");
			Util::SetResourceName(waterHeightTexture.get(), "SSPP::OrthographicWaterHeightField");
		}
		if (!waterTerrainDepthTexture) {
			D3D11_TEXTURE2D_DESC depthDesc{};
			depthDesc.Width = kWaterDimension;
			depthDesc.Height = kWaterDimension;
			depthDesc.MipLevels = 1;
			depthDesc.ArraySize = 1;
			depthDesc.Format = DXGI_FORMAT_D32_FLOAT;
			depthDesc.SampleDesc.Count = 1;
			depthDesc.Usage = D3D11_USAGE_DEFAULT;
			depthDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
			DX::ThrowIfFailed(a_device->CreateTexture2D(
				&depthDesc, nullptr, waterTerrainDepthTexture.put()));
			DX::ThrowIfFailed(a_device->CreateDepthStencilView(
				waterTerrainDepthTexture.get(), nullptr, waterTerrainDepthDSV.put()));
			Util::SetResourceName(waterTerrainDepthDSV.get(), "SSPP::OrthographicWaterTerrainDepth DSV");
			Util::SetResourceName(
				waterTerrainDepthTexture.get(), "SSPP::OrthographicWaterTerrainDepth");
		}
	}

	void OrthographicHeightField::SetupDebugResources(ID3D11Device* a_device)
	{
		D3D11_TEXTURE2D_DESC debugDesc{};
		debugDesc.Width = dimension;
		debugDesc.Height = dimension;
		debugDesc.MipLevels = 1;
		debugDesc.ArraySize = 1;
		debugDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		debugDesc.SampleDesc.Count = 1;
		debugDesc.Usage = D3D11_USAGE_DEFAULT;
		debugDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		if (!debugTexture) {
			DX::ThrowIfFailed(a_device->CreateTexture2D(&debugDesc, nullptr, debugTexture.put()));
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(debugTexture.get(), nullptr, debugSRV.put()));
			Util::SetResourceName(debugSRV.get(), "SSPP::OrthographicHeightDebug SRV");
			DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(debugTexture.get(), nullptr, debugUAV.put()));
			Util::SetResourceName(debugUAV.get(), "SSPP::OrthographicHeightDebug UAV");
			Util::SetResourceName(debugTexture.get(), "SSPP::OrthographicHeightDebug");
		}

		if (!occlusionDebugTexture) {
			DX::ThrowIfFailed(a_device->CreateTexture2D(&debugDesc, nullptr, occlusionDebugTexture.put()));
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(occlusionDebugTexture.get(), nullptr, occlusionDebugSRV.put()));
			Util::SetResourceName(occlusionDebugSRV.get(), "SSPP::OrthographicOcclusionDebug SRV");
			DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(occlusionDebugTexture.get(), nullptr, occlusionDebugUAV.put()));
			Util::SetResourceName(occlusionDebugUAV.get(), "SSPP::OrthographicOcclusionDebug UAV");
			Util::SetResourceName(occlusionDebugTexture.get(), "SSPP::OrthographicOcclusionDebug");
		}

		debugDesc.Width = kWaterDimension;
		debugDesc.Height = kWaterDimension;
		if (!waterDebugTexture) {
			DX::ThrowIfFailed(a_device->CreateTexture2D(&debugDesc, nullptr, waterDebugTexture.put()));
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(waterDebugTexture.get(), nullptr, waterDebugSRV.put()));
			Util::SetResourceName(waterDebugSRV.get(), "SSPP::OrthographicWaterHeightDebug SRV");
			DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(waterDebugTexture.get(), nullptr, waterDebugUAV.put()));
			Util::SetResourceName(waterDebugUAV.get(), "SSPP::OrthographicWaterHeightDebug UAV");
			Util::SetResourceName(waterDebugTexture.get(), "SSPP::OrthographicWaterHeightDebug");
		}
	}

	void OrthographicHeightField::SetupCapturePipelineResources(ID3D11Device* a_device)
	{
		const auto waterSurfaceDesc =
			StructuredBufferDesc<WaterSurfaceGPU>(kMaximumWaterSurfaces, false, true);
		DX::ThrowIfFailed(a_device->CreateBuffer(&waterSurfaceDesc, nullptr, waterSurfaceBuffer.put()));
		D3D11_SHADER_RESOURCE_VIEW_DESC waterSurfaceSRVDesc{};
		waterSurfaceSRVDesc.Format = DXGI_FORMAT_UNKNOWN;
		waterSurfaceSRVDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		waterSurfaceSRVDesc.BufferEx.FirstElement = 0;
		waterSurfaceSRVDesc.BufferEx.NumElements = static_cast<UINT>(kMaximumWaterSurfaces);
		DX::ThrowIfFailed(a_device->CreateShaderResourceView(
			waterSurfaceBuffer.get(), &waterSurfaceSRVDesc, waterSurfaceSRV.put()));
		Util::SetResourceName(waterSurfaceSRV.get(), "SSPP::OrthographicWaterSurfaces SRV");
		Util::SetResourceName(waterSurfaceBuffer.get(), "SSPP::OrthographicWaterSurfaces");

		D3D11_BLEND_DESC blendDesc{};
		blendDesc.RenderTarget[0].BlendEnable = true;
		blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_MAX;
		blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
		DX::ThrowIfFailed(a_device->CreateBlendState(&blendDesc, maxBlendState.put()));
		Util::SetResourceName(maxBlendState.get(), "SSPP::OrthographicHeightMaxBlend");

		D3D11_DEPTH_STENCIL_DESC depthStateDesc{};
		depthStateDesc.DepthEnable = true;
		depthStateDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		depthStateDesc.DepthFunc = D3D11_COMPARISON_LESS;
		DX::ThrowIfFailed(a_device->CreateDepthStencilState(&depthStateDesc, waterDepthState.put()));
		Util::SetResourceName(waterDepthState.get(), "SSPP::OrthographicWaterDepthState");

		D3D11_RASTERIZER_DESC rasterDesc{};
		rasterDesc.FillMode = D3D11_FILL_SOLID;
		rasterDesc.CullMode = D3D11_CULL_NONE;
		rasterDesc.DepthClipEnable = false;
		DX::ThrowIfFailed(a_device->CreateRasterizerState(&rasterDesc, rasterizerState.put()));
		Util::SetResourceName(rasterizerState.get(), "SSPP::OrthographicHeightRasterizer");

		captureCB = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<CaptureCB>(), "SSPP::OrthographicHeightCaptureCB");
		debugCB = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<DebugCB>(), "SSPP::OrthographicHeightDebugCB");
	}

	void OrthographicHeightField::EnsureShaders()
	{
		auto* device = globals::d3d::device;
		if (!device)
			return;
		constexpr auto updatePath = L"Data\\Shaders\\ScreenSpacePhysicalParticles\\OrthographicHeightUpdate.hlsl";
		if (!scrollCS)
			scrollCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(updatePath, {}, "cs_5_0", "ScrollMain")));
		if (!regionGS)
			regionGS.attach(static_cast<ID3D11GeometryShader*>(Util::CompileShader(updatePath, { { "GSHADER", "1" } }, "gs_5_0", "Main")));
		constexpr auto capturePath = L"Data\\Shaders\\ScreenSpacePhysicalParticles\\OrthographicHeightCapture.hlsl";
		if (!captureVS)
			captureVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(capturePath, {}, "vs_5_0", "main", captureVSBlob.put())));
		if (!capturePS)
			capturePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(capturePath, {}, "ps_5_0")));
		if (!waterTerrainVS)
			waterTerrainVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(capturePath, { { "WATER_TERRAIN_VSHADER", "" } }, "vs_5_0")));
		if (!waterCaptureVS)
			waterCaptureVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(capturePath, { { "WATER_VSHADER", "" } }, "vs_5_0")));
		if (!waterCapturePS)
			waterCapturePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(capturePath, { { "WATER_PSHADER", "" } }, "ps_5_0")));
		if (!debugCS) {
			debugCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
				L"Data\\Shaders\\ScreenSpacePhysicalParticles\\OrthographicHeightDebugCS.hlsl",
				{},
				"cs_5_0",
				"Main")));
		}
	}

	bool OrthographicHeightField::DrawGeometry(
		RE::BSGeometry* a_geometry,
		float2 a_center,
		float a_halfExtent,
		float a_topZ,
		float a_bottomZ)
	{
		const auto draw = Utils::PrepareCaptureDraw(a_geometry, inputLayouts, captureVSBlob.get());
		if (!draw)
			return false;

		CaptureCB constants{};
		const auto rows = Utils::CaptureWorldRows(a_geometry->world);
		constants.worldRow0 = rows[0];
		constants.worldRow1 = rows[1];
		constants.worldRow2 = rows[2];
		constants.center = a_center;
		constants.halfExtent = a_halfExtent;
		constants.captureTopZ = a_topZ;
		constants.captureBottomZ = a_bottomZ;
		constants.occlusionTopZ = occlusionTopZ;
		constants.occlusionBottomZ = occlusionBottomZ;
		captureCB->Update(constants);

		auto* context = globals::d3d::context;
		ID3D11Buffer* constantsBuffer = captureCB->CB();
		context->VSSetConstantBuffers(0, 1, &constantsBuffer);
		context->PSSetConstantBuffers(0, 1, &constantsBuffer);
		Utils::IssueCaptureDraw(context, *draw);
		return true;
	}

	bool OrthographicHeightField::PrepareCapture(bool a_captureAllowed, CaptureContext& a_context)
	{
		ApplyPendingReset();
		if (!a_captureAllowed)
			return false;
		SetupResources();
		EnsureShaders();
		if (!heightRTV || !occlusionRTV || !scrollCS || !regionGS || !updateCB ||
			!waterHeightRTV || !waterTerrainDepthDSV || !captureVS || !capturePS ||
			!waterTerrainVS || !waterCaptureVS || !waterCapturePS ||
			!waterSurfaceBuffer || !waterSurfaceSRV || !waterDepthState ||
			!captureCB || !globals::game::tes || !globals::state) {
			return false;
		}

		auto* player = globals::game::player;
		a_context.cell = player ? player->GetParentCell() : nullptr;
		if (!a_context.cell)
			return false;
		a_context.frame = globals::state->frameCount;
		if (!captureFrame.IsNewFrame(a_context.frame))
			return false;

		a_context.worldspace = a_context.cell->GetRuntimeData().worldSpace;
		a_context.worldspaceKey = a_context.worldspace ? a_context.worldspace->GetFormID() : 0U;
		a_context.cellKey = a_context.cell->GetFormID();
		a_context.interior = a_context.cell->IsInteriorCell();
		a_context.playerPosition = player->GetPosition();
		if (!std::isfinite(a_context.playerPosition.x) || !std::isfinite(a_context.playerPosition.y) ||
			!std::isfinite(a_context.playerPosition.z)) {
			return false;
		}
		const auto measuredPlayerHeight = player->GetHeight();
		const auto playerHeight = std::isfinite(measuredPlayerHeight) ?
		                              std::clamp(measuredPlayerHeight, 32.0F, 512.0F) :
		                              128.0F;
		a_context.manualRecapture = recaptureRequested;
		a_context.sceneKey =
			a_context.interior || !a_context.worldspace ? a_context.cellKey : a_context.worldspaceKey;
		const float scrollStep = CenterStep(dimension);
		a_context.nextCenter = float2{
			std::floor(a_context.playerPosition.x / scrollStep) * scrollStep,
			std::floor(a_context.playerPosition.y / scrollStep) * scrollStep
		};
		a_context.nextTop =
			a_context.playerPosition.z + playerHeight * (a_context.interior ? 1.0F : 2.0F);
		const bool bandChanged = std::abs(a_context.nextTop - topZ) >= kSolidWorldUnitsPerTexel;
		const bool bandCaptureDue =
			bandChanged && a_context.frame - lastBandCaptureFrame >= kMinimumBandCaptureFrames;
		const bool reuse =
			ready && !a_context.manualRecapture && solidSceneKey == a_context.sceneKey && !bandCaptureDue;
		// Texture rows run southward, opposite world Y.
		const auto shiftX = static_cast<std::int32_t>(std::clamp(
			(a_context.nextCenter.x - center.x) / kSolidWorldUnitsPerTexel,
			-static_cast<float>(dimension),
			static_cast<float>(dimension)));
		const auto shiftY = static_cast<std::int32_t>(std::clamp(
			(center.y - a_context.nextCenter.y) / kSolidWorldUnitsPerTexel,
			-static_cast<float>(dimension),
			static_cast<float>(dimension)));
		a_context.update = OrthographicHeightUpdate::Build(dimension, { shiftX, shiftY }, reuse);
		const bool solidCaptureDue = a_context.update.regionCount != 0;
		a_context.solidWorldRoot = solidCaptureDue ? RE::Main::WorldRootNode() : nullptr;
		a_context.captureSolid = solidCaptureDue && a_context.solidWorldRoot;
		if (solidCaptureDue && !a_context.solidWorldRoot) {
			if (!worldRootUnavailableLogged) {
				logger::warn("[SSPP] Orthographic solid capture skipped: world root unavailable");
				worldRootUnavailableLogged = true;
			}
		} else if (a_context.solidWorldRoot) {
			worldRootUnavailableLogged = false;
		}
		const bool waterContextChanged =
			!hasCaptureAnchor || a_context.worldspaceKey != lastWorldspaceKey ||
			a_context.cellKey != lastCellKey || a_context.interior != lastInterior;
		a_context.waterSnapshot = waterSystemSnapshot.load(std::memory_order_acquire);
		a_context.waterSnapshotMatches =
			a_context.waterSnapshot &&
			a_context.waterSnapshot->generation ==
				waterSnapshotGeneration.load(std::memory_order_acquire) &&
			a_context.waterSnapshot->worldspaceKey == a_context.worldspaceKey &&
			a_context.waterSnapshot->cellKey == a_context.cellKey &&
			a_context.waterSnapshot->interior == a_context.interior;
		const bool waterSnapshotChanged =
			a_context.waterSnapshotMatches &&
			a_context.waterSnapshot->revision != lastWaterSnapshotRevision;
		if (a_context.manualRecapture || waterContextChanged || !a_context.waterSnapshotMatches)
			QueueWaterSystemSnapshot();
		a_context.captureWater =
			a_context.manualRecapture || waterContextChanged || waterSnapshotChanged;
		return a_context.captureSolid || a_context.captureWater;
	}

	bool OrthographicHeightField::MissesSolidCapture(const CaptureContext& a_context, const RE::NiBound& a_bound) const noexcept
	{
		return !OverlapsCapture(a_bound, center, halfExtent, std::numeric_limits<float>::max(), bottomZ) ||
		       !a_context.update.Touches(
				   (a_bound.center.x - center.x + halfExtent) / kSolidWorldUnitsPerTexel,
				   (center.y + halfExtent - a_bound.center.y) / kSolidWorldUnitsPerTexel,
				   std::abs(a_bound.radius) / kSolidWorldUnitsPerTexel);
	}

	RE::BSVisit::BSVisitControl OrthographicHeightField::CollectSolidCandidate(
		CaptureContext& a_context,
		RE::BSGeometry* a_geometry)
	{
		if (!a_geometry || MissesSolidCapture(a_context, a_geometry->worldBound) ||
			solidSeenScratch.contains(a_geometry))
			return RE::BSVisit::BSVisitControl::kContinue;
		if (!Utils::IsPositionOnlyCaptureGeometry(a_geometry))
			return RE::BSVisit::BSVisitControl::kContinue;
		if (solidCandidateScratch.size() >= kMaximumCapturedGeometry) {
			a_context.captureTruncated = true;
			return RE::BSVisit::BSVisitControl::kContinue;
		}
		solidSeenScratch.insert(a_geometry);
		solidCandidateScratch.emplace_back(a_geometry);
		occlusionTopZ = std::max(occlusionTopZ,
			a_geometry->worldBound.center.z + std::abs(a_geometry->worldBound.radius));
		return RE::BSVisit::BSVisitControl::kContinue;
	}

	RE::BSVisit::BSVisitControl OrthographicHeightField::CollectWaterTerrainCandidate(
		CaptureContext& a_context,
		RE::BSGeometry* a_geometry)
	{
		if (!a_geometry)
			return RE::BSVisit::BSVisitControl::kContinue;
		if (!OverlapsCapture(
				a_geometry->worldBound,
				waterCenter,
				waterHalfExtent,
				kMaximumValidWaterHeight,
				-kMaximumValidWaterHeight)) {
			return RE::BSVisit::BSVisitControl::kContinue;
		}
		const auto& data = a_geometry->GetGeometryRuntimeData();
		if (!data.shaderProperty || !data.shaderProperty->flags.all(
										RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape)) {
			return RE::BSVisit::BSVisitControl::kContinue;
		}
		if (waterTerrainSeenScratch.contains(a_geometry) ||
			!Utils::IsPositionOnlyCaptureGeometry(a_geometry))
			return RE::BSVisit::BSVisitControl::kContinue;
		if (waterTerrainCandidateScratch.size() >= kMaximumCapturedGeometry) {
			a_context.waterTerrainCaptureTruncated = true;
			return RE::BSVisit::BSVisitControl::kContinue;
		}
		waterTerrainSeenScratch.insert(a_geometry);
		waterTerrainCandidateScratch.emplace_back(a_geometry);
		return RE::BSVisit::BSVisitControl::kContinue;
	}

	void OrthographicHeightField::CollectGeometryCandidates(CaptureContext& a_context)
	{
		auto collectSolidCandidate = [&](RE::BSGeometry* a_geometry) {
			return CollectSolidCandidate(a_context, a_geometry);
		};
		auto collectWaterTerrainCandidate = [&](RE::BSGeometry* a_geometry) {
			return CollectWaterTerrainCandidate(a_context, a_geometry);
		};
		const auto missesSolidCapture = [&](const RE::NiBound& a_bound) {
			return MissesSolidCapture(a_context, a_bound);
		};
		const auto collectSolidRoot = [&](RE::NiAVObject* a_root) {
			if (a_context.captureSolid)
				Utils::TraverseCaptureGeometries(a_root, collectSolidCandidate, missesSolidCapture);
		};
		const auto collectWaterTerrainRoot = [&](RE::NiAVObject* a_root) {
			if (a_context.captureWater && !a_context.interior)
				Utils::TraverseCaptureGeometries(a_root, collectWaterTerrainCandidate);
		};
		{
			CS_GPU_PASS("SSPP::HeightPreparation");
			recaptureRequested = a_context.manualRecapture && !a_context.captureSolid;

			if (!a_context.interior) {
				if (const auto* coordinates = a_context.cell->GetCoordinates()) {
					a_context.centerCellX = coordinates->cellX;
					a_context.centerCellY = coordinates->cellY;
				} else {
					Util::WorldToCell(
						a_context.playerPosition, a_context.centerCellX, a_context.centerCellY);
				}
			}
			if (a_context.captureSolid) {
				center = a_context.nextCenter;
				halfExtent = static_cast<float>(dimension) * kSolidWorldUnitsPerTexel * 0.5F;
				if (!a_context.update.preserve) {
					topZ = a_context.nextTop;
					bottomZ = topZ - kVerticalRange;
					occlusionTopZ = topZ;
					occlusionBottomZ = bottomZ;
				}
			}
			if (a_context.captureWater) {
				waterCenter = a_context.interior ?
				                  float2{ a_context.playerPosition.x, a_context.playerPosition.y } :
				                  float2{
									  (static_cast<float>(a_context.centerCellX) + 0.5F) * kExteriorCellWidth,
									  (static_cast<float>(a_context.centerCellY) + 0.5F) * kExteriorCellWidth
								  };
				waterHalfExtent = kExteriorHalfExtent;
			}

			solidCandidateScratch.clear();
			solidSeenScratch.clear();
			waterTerrainCandidateScratch.clear();
			waterTerrainSeenScratch.clear();
			solidCandidateScratch.reserve(2048);
			solidSeenScratch.reserve(4096);
			waterTerrainCandidateScratch.reserve(1024);
			waterTerrainSeenScratch.reserve(2048);
		}
		{
			CS_GPU_PASS("SSPP::HeightWorldTraversal");
			if (a_context.captureSolid)
				collectSolidRoot(a_context.solidWorldRoot);
		}
		{
			CS_GPU_PASS("SSPP::HeightTerrainTraversal");

			if (!a_context.interior) {
				if (auto* gridCells = globals::game::tes->gridCells) {
					for (std::uint32_t gridX = 0; gridX < gridCells->length; ++gridX) {
						for (std::uint32_t gridY = 0; gridY < gridCells->length; ++gridY) {
							auto* gridCell = gridCells->GetCell(gridX, gridY);
							if (!gridCell || !gridCell->IsAttached() || gridCell->IsInteriorCell())
								continue;
							if (a_context.worldspace &&
								gridCell->GetRuntimeData().worldSpace != a_context.worldspace)
								continue;
							const auto* coordinates = gridCell->GetCoordinates();
							if (!coordinates)
								continue;
							const float cellMinimumX =
								static_cast<float>(coordinates->cellX) * kExteriorCellWidth;
							const float cellMinimumY =
								static_cast<float>(coordinates->cellY) * kExteriorCellWidth;
							const bool overlapsSolid = a_context.captureSolid &&
							                           cellMinimumX + kExteriorCellWidth >= center.x - halfExtent &&
							                           cellMinimumX <= center.x + halfExtent &&
							                           cellMinimumY + kExteriorCellWidth >= center.y - halfExtent &&
							                           cellMinimumY <= center.y + halfExtent;
							const bool overlapsWater =
								a_context.captureWater &&
								std::abs(coordinates->cellX - a_context.centerCellX) <= 1 &&
								std::abs(coordinates->cellY - a_context.centerCellY) <= 1;
							if (!overlapsSolid && !overlapsWater)
								continue;

							if (overlapsWater &&
								a_context.capturedCellCount < a_context.capturedCells.size()) {
								a_context.capturedCells[a_context.capturedCellCount++] = gridCell;
							}
							auto& runtime = gridCell->GetRuntimeData();
							if (runtime.cellLand && runtime.cellLand->loadedData) {
								for (auto* terrainNode : runtime.cellLand->loadedData->mesh) {
									if (!terrainNode)
										continue;
									if (overlapsSolid)
										collectSolidRoot(terrainNode);
									if (overlapsWater)
										collectWaterTerrainRoot(terrainNode);
								}
							}
						}
					}
				}
			}
		}
	}

	void OrthographicHeightField::PrepareWaterSurfaces(CaptureContext& a_context)
	{
		CS_GPU_PASS("SSPP::HeightWaterPreparation");
		waterCandidateScratch.clear();
		waterCandidateScratch.reserve(32);
		const auto addWaterSurface = [&](float a_minimumX,
										 float a_minimumY,
										 float a_maximumX,
										 float a_maximumY,
										 float a_height) {
			if (!std::isfinite(a_minimumX) || !std::isfinite(a_minimumY) ||
				!std::isfinite(a_maximumX) || !std::isfinite(a_maximumY) ||
				a_minimumX >= a_maximumX || a_minimumY >= a_maximumY ||
				!IsValidWaterHeight(a_height)) {
				return;
			}
			waterCandidateScratch.push_back({ { a_minimumX, a_minimumY },
				{ a_maximumX, a_maximumY },
				a_height,
				{} });
		};
		if (a_context.captureWater && !a_context.interior) {
			for (std::size_t index = 0; index < a_context.capturedCellCount; ++index) {
				auto* waterCell = a_context.capturedCells[index];
				if (!waterCell || !waterCell->cellFlags.any(RE::TESObjectCELL::Flag::kHasWater))
					continue;
				const auto* coordinates = waterCell ? waterCell->GetCoordinates() : nullptr;
				if (!coordinates)
					continue;
				const auto minimumX = static_cast<float>(coordinates->cellX) * kExteriorCellWidth;
				const auto minimumY = static_cast<float>(coordinates->cellY) * kExteriorCellWidth;
				addWaterSurface(
					minimumX,
					minimumY,
					minimumX + kExteriorCellWidth,
					minimumY + kExteriorCellWidth,
					waterCell->GetExteriorWaterHeight());
			}
		}
		if (a_context.captureWater && a_context.waterSnapshotMatches) {
			for (const auto& surface : a_context.waterSnapshot->surfaces) {
				addWaterSurface(
					surface.minimum.x,
					surface.minimum.y,
					surface.maximum.x,
					surface.maximum.y,
					surface.height);
			}
		}

		for (const auto& surface : waterCandidateScratch) {
			if (surface.maximum.x < waterCenter.x - waterHalfExtent ||
				surface.minimum.x > waterCenter.x + waterHalfExtent ||
				surface.maximum.y < waterCenter.y - waterHalfExtent ||
				surface.minimum.y > waterCenter.y + waterHalfExtent) {
				continue;
			}
			if (a_context.waterSurfaceCount >= a_context.waterSurfaces.size()) {
				a_context.waterCaptureTruncated = true;
				break;
			}
			a_context.waterSurfaces[a_context.waterSurfaceCount++] = surface;
			a_context.waterMinimumHeight = std::min(a_context.waterMinimumHeight, surface.height);
			a_context.waterMaximumHeight = std::max(a_context.waterMaximumHeight, surface.height);
		}
	}

	void OrthographicHeightField::CaptureSolidGPU(const CaptureContext& a_context)
	{
		auto* context = globals::d3d::context;
		const float clear[4]{ kMissingHeight, 0.0F, 0.0F, 0.0F };
		ID3D11ShaderResourceView* nullSRVs[3]{};
		{
			CS_GPU_PASS("SSPP::OrthographicSolidCapture");
			context->OMSetRenderTargets(0, nullptr, nullptr);
			if (!a_context.update.preserve) {
				context->ClearRenderTargetView(heightRTV.get(), clear);
				context->ClearRenderTargetView(occlusionRTV.get(), clear);
				context->ClearRenderTargetView(terrainHeightRTV.get(), clear);
			} else {
				ID3D11UnorderedAccessView* outputs[]{ scratchHeightUAV.get(), scratchOcclusionUAV.get(), scratchTerrainUAV.get() };
				context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
				updateCB->Update(a_context.update);
				ID3D11Buffer* constants = updateCB->CB();
				context->CSSetConstantBuffers(1, 1, &constants);
				ID3D11ShaderResourceView* inputs[]{ baseHeightSRV.get(), occlusionSRV.get(), terrainHeightSRV.get() };
				context->CSSetShaderResources(0, 3, inputs);
				context->CSSetShader(scrollCS.get(), nullptr, 0);
				context->Dispatch((dimension + 7U) / 8U, (dimension + 7U) / 8U, 1);
				context->CSSetShaderResources(0, 3, nullSRVs);
				ID3D11UnorderedAccessView* nullOutputs[3]{};
				context->CSSetUnorderedAccessViews(0, 3, nullOutputs, nullptr);
				context->CSSetShader(nullptr, nullptr, 0);
				std::swap(heightTexture, scratchHeight);
				std::swap(heightRTV, scratchHeightRTV);
				std::swap(heightSRV, scratchHeightSRV);
				std::swap(heightUAV, scratchHeightUAV);
				std::swap(occlusionTexture, scratchOcclusion);
				std::swap(occlusionRTV, scratchOcclusionRTV);
				std::swap(occlusionSRV, scratchOcclusionSRV);
				std::swap(occlusionUAV, scratchOcclusionUAV);
				std::swap(terrainHeightTexture, scratchTerrain);
				std::swap(terrainHeightRTV, scratchTerrainRTV);
				std::swap(terrainHeightSRV, scratchTerrainSRV);
				std::swap(terrainHeightUAV, scratchTerrainUAV);
			}
			updateCB->Update(a_context.update);
			ID3D11Buffer* regionConstants = updateCB->CB();
			context->GSSetConstantBuffers(1, 1, &regionConstants);
			context->GSSetShader(a_context.update.preserve ? regionGS.get() : nullptr, nullptr, 0);
			const D3D11_VIEWPORT viewport{ 0.0F, 0.0F, static_cast<float>(dimension), static_cast<float>(dimension), 0.0F, 1.0F };
			context->RSSetViewports(1, &viewport);
			ID3D11RenderTargetView* targets[] = { heightRTV.get(), occlusionRTV.get(), terrainHeightRTV.get() };
			bool terrainTargetBound = true;
			context->OMSetRenderTargets(3, targets, nullptr);
			context->VSSetShader(captureVS.get(), nullptr, 0);
			context->PSSetShader(capturePS.get(), nullptr, 0);
			capturedTerrainCount = 0;
			capturedStaticCount = 0;
			for (const auto& candidate : solidCandidateScratch) {
				const auto& flags = candidate->GetGeometryRuntimeData().shaderProperty->flags;
				const bool isTerrain = flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape);
				if (isTerrain != terrainTargetBound) {
					targets[2] = isTerrain ? terrainHeightRTV.get() : nullptr;
					context->OMSetRenderTargets(3, targets, nullptr);
					terrainTargetBound = isTerrain;
				}
				if (DrawGeometry(candidate.get(), center, halfExtent, topZ, bottomZ))
					isTerrain ? ++capturedTerrainCount : ++capturedStaticCount;
			}
		}
		context->OMSetRenderTargets(0, nullptr, nullptr);
		context->GSSetShader(nullptr, nullptr, 0);
		context->CopyResource(baseHeightTexture.get(), heightTexture.get());
		heightOverlayApplied = false;
		ready = true;
		solidSceneKey = a_context.sceneKey;
		++(a_context.update.preserve ? scrollCaptureCount : fullCaptureCount);
		if (!a_context.update.preserve)
			lastBandCaptureFrame = a_context.frame;
	}

	void OrthographicHeightField::CaptureWaterGPU(const CaptureContext& a_context)
	{
		auto* context = globals::d3d::context;
		const float clear[4]{ kMissingHeight, 0.0F, 0.0F, 0.0F };
		const D3D11_VIEWPORT viewport{
			0.0F, 0.0F, static_cast<float>(kWaterDimension), static_cast<float>(kWaterDimension), 0.0F, 1.0F
		};
		{
			CS_GPU_PASS("SSPP::OrthographicWaterCapture");
			context->RSSetViewports(1, &viewport);
			context->ClearRenderTargetView(waterHeightRTV.get(), clear);
			context->ClearDepthStencilView(
				waterTerrainDepthDSV.get(), D3D11_CLEAR_DEPTH, 1.0F, 0U);
			capturedWaterSurfaceCount = 0;
			if (a_context.waterSurfaceCount > 0) {
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (SUCCEEDED(context->Map(
						waterSurfaceBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
					std::memcpy(
						mapped.pData,
						a_context.waterSurfaces.data(),
						sizeof(WaterSurfaceGPU) * a_context.waterSurfaceCount);
					context->Unmap(waterSurfaceBuffer.get(), 0);

					CaptureCB constants{};
					constants.center = waterCenter;
					constants.halfExtent = waterHalfExtent;
					constants.captureTopZ = kMaximumValidWaterHeight;
					constants.captureBottomZ = -kMaximumValidWaterHeight;
					captureCB->Update(constants);

					context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFU);
					context->OMSetDepthStencilState(waterDepthState.get(), 0U);
					context->OMSetRenderTargets(0, nullptr, waterTerrainDepthDSV.get());
					context->VSSetShader(waterTerrainVS.get(), nullptr, 0);
					context->PSSetShader(nullptr, nullptr, 0);
					for (const auto& candidate : waterTerrainCandidateScratch) {
						DrawGeometry(
							candidate.get(),
							waterCenter,
							waterHalfExtent,
							kMaximumValidWaterHeight,
							-kMaximumValidWaterHeight);
					}

					ID3D11RenderTargetView* waterTarget = waterHeightRTV.get();
					context->OMSetBlendState(maxBlendState.get(), nullptr, 0xFFFFFFFFU);
					context->OMSetRenderTargets(1, &waterTarget, waterTerrainDepthDSV.get());
					context->IASetInputLayout(nullptr);
					context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
					ID3D11Buffer* nullVertexBuffer{};
					UINT zero{};
					context->IASetVertexBuffers(0, 1, &nullVertexBuffer, &zero, &zero);
					context->VSSetShader(waterCaptureVS.get(), nullptr, 0);
					context->PSSetShader(waterCapturePS.get(), nullptr, 0);
					ID3D11ShaderResourceView* surfaces = waterSurfaceSRV.get();
					ID3D11Buffer* constantsBuffer = captureCB->CB();
					context->VSSetShaderResources(0, 1, &surfaces);
					context->VSSetConstantBuffers(0, 1, &constantsBuffer);
					context->PSSetConstantBuffers(0, 1, &constantsBuffer);
					context->DrawInstanced(6, a_context.waterSurfaceCount, 0, 0);
					ID3D11ShaderResourceView* nullSRV{};
					context->VSSetShaderResources(0, 1, &nullSRV);
					capturedWaterSurfaceCount = a_context.waterSurfaceCount;
				}
			}
		}
		capturedWaterMinimumHeight = a_context.waterSurfaceCount > 0 ? a_context.waterMinimumHeight : 0.0F;
		capturedWaterMaximumHeight = a_context.waterSurfaceCount > 0 ? a_context.waterMaximumHeight : 0.0F;
		waterReady = capturedWaterSurfaceCount > 0;
		lastWorldspaceKey = a_context.worldspaceKey;
		lastCellKey = a_context.cellKey;
		lastInterior = a_context.interior;
		hasCaptureAnchor = true;
		if (a_context.waterSnapshotMatches)
			lastWaterSnapshotRevision = a_context.waterSnapshot->revision;
	}

	void OrthographicHeightField::FinishCapture(const CaptureContext& a_context)
	{
		solidCandidateScratch.clear();
		solidSeenScratch.clear();
		waterTerrainCandidateScratch.clear();
		waterTerrainSeenScratch.clear();
		waterCandidateScratch.clear();

		if (a_context.captureSolid && a_context.captureTruncated)
			logger::warn("[SSPP] Orthographic height capture reached its {}-geometry safety cap", kMaximumCapturedGeometry);
		if (a_context.captureWater && a_context.waterCaptureTruncated)
			logger::warn("[SSPP] Orthographic water capture reached its {}-surface safety cap", kMaximumWaterSurfaces);
		if (a_context.captureWater && a_context.waterTerrainCaptureTruncated)
			logger::warn("[SSPP] Orthographic water terrain capture reached its {}-geometry safety cap", kMaximumCapturedGeometry);
	}

	void OrthographicHeightField::ApplySolidOverlays(bool a_capturedSolid)
	{
		if (!ready || !baseHeightTexture || !baseHeightSRV || !terrainHeightSRV || !heightTexture || !heightUAV)
			return;
		auto* context = globals::d3d::context;
		if (!context)
			return;

		bool anyOverlay = false;
		Feature::ForEachLoadedFeature("HasHeightFieldOverlay", [&](Feature* feature) {
			anyOverlay |= feature->HasHeightFieldOverlay();
		});
		if (!anyOverlay) {
			if (heightOverlayApplied && !a_capturedSolid)
				context->CopyResource(heightTexture.get(), baseHeightTexture.get());
			heightOverlayApplied = false;
			return;
		}

		if (!a_capturedSolid)
			context->CopyResource(heightTexture.get(), baseHeightTexture.get());

		Feature::HeightFieldOverlayContext overlayContext{};
		overlayContext.context = context;
		overlayContext.baseHeightSRV = baseHeightSRV.get();
		overlayContext.terrainHeightSRV = terrainHeightSRV.get();
		overlayContext.heightUAV = heightUAV.get();
		overlayContext.dimension = dimension;
		overlayContext.centerX = center.x;
		overlayContext.centerY = center.y;
		overlayContext.halfExtent = halfExtent;
		overlayContext.texelSize = kSolidWorldUnitsPerTexel;
		overlayContext.missingHeight = kMissingHeight;
		Feature::ForEachLoadedFeature(
			"ApplyHeightFieldOverlay",
			[&](Feature* feature) {
				if (feature->HasHeightFieldOverlay())
					feature->ApplyHeightFieldOverlay(overlayContext);
			},
			true);
		heightOverlayApplied = true;
	}

	void OrthographicHeightField::Capture(bool a_captureAllowed)
	{
		CS_GPU_PASS("SSPP::HeightCapturePreparation");
		CaptureContext captureContext{};
		if (!PrepareCapture(a_captureAllowed, captureContext)) {
			const auto currentFrame = globals::state ? globals::state->frameCount : 0U;
			if (a_captureAllowed && ready && currentFrame != lastOverlayFrame) {
				lastOverlayFrame = currentFrame;
				ApplySolidOverlays(false);
			}
			return;
		}
		CollectGeometryCandidates(captureContext);
		PrepareWaterSurfaces(captureContext);

		auto* context = globals::d3d::context;
		context->GSSetShader(nullptr, nullptr, 0);
		context->HSSetShader(nullptr, nullptr, 0);
		context->DSSetShader(nullptr, nullptr, 0);
		ID3D11ShaderResourceView* nullSRVs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
		context->VSSetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, nullSRVs);
		context->PSSetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, nullSRVs);
		context->CSSetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, nullSRVs);
		context->OMSetBlendState(maxBlendState.get(), nullptr, 0xFFFFFFFFU);
		context->OMSetDepthStencilState(nullptr, 0U);
		context->RSSetState(rasterizerState.get());
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		if (captureContext.captureSolid)
			CaptureSolidGPU(captureContext);
		if (captureContext.captureWater)
			CaptureWaterGPU(captureContext);

		context->OMSetRenderTargets(0, nullptr, nullptr);
		FinishCapture(captureContext);
		lastOverlayFrame = captureContext.frame;
		ApplySolidOverlays(captureContext.captureSolid);
	}

	void OrthographicHeightField::UpdateDebug(bool a_solidEnabled, bool a_waterEnabled, bool a_occlusionEnabled)
	{
		if ((!a_solidEnabled && !a_waterEnabled && !a_occlusionEnabled) || !debugCB)
			return;
		EnsureShaders();
		if (!debugCS)
			return;

		auto* context = globals::d3d::context;
		ID3D11Buffer* constantsBuffer = debugCB->CB();
		context->CSSetConstantBuffers(0, 1, &constantsBuffer);
		context->CSSetShader(debugCS.get(), nullptr, 0);
		const float clear[4]{};
		const auto dispatch = [&](bool a_enabled,
								  bool a_ready,
								  ID3D11ShaderResourceView* a_source,
								  ID3D11UnorderedAccessView* a_output,
								  std::uint32_t a_dimension,
								  float a_minimumHeight,
								  float a_maximumHeight,
								  float a_previewMode,
								  std::uint32_t a_pass) {
			if (!a_enabled || !a_output)
				return;
			if (!a_ready || !a_source) {
				context->ClearUnorderedAccessViewFloat(a_output, clear);
				return;
			}
			DebugCB constants{
				a_minimumHeight,
				a_maximumHeight,
				kMissingHeight,
				a_previewMode
			};
			debugCB->Update(constants);
			context->CSSetShaderResources(0, 1, &a_source);
			context->CSSetUnorderedAccessViews(0, 1, &a_output, nullptr);
			{
				CS_GPU_PASS_INDEXED(a_pass, "SSPP::OrthographicHeightDebug", "SSPP::OrthographicOcclusionDebug", "SSPP::OrthographicWaterHeightDebug");
				context->Dispatch(
					(a_dimension + kDebugThreads - 1) / kDebugThreads,
					(a_dimension + kDebugThreads - 1) / kDebugThreads,
					1);
			}
			ID3D11ShaderResourceView* nullSRV{};
			ID3D11UnorderedAccessView* nullUAV{};
			context->CSSetShaderResources(0, 1, &nullSRV);
			context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		};
		dispatch(
			a_solidEnabled,
			ready,
			heightSRV.get(),
			debugUAV.get(),
			dimension,
			bottomZ,
			topZ,
			0.0F,
			0U);
		dispatch(a_occlusionEnabled, ready, occlusionSRV.get(), occlusionDebugUAV.get(),
			dimension, bottomZ, topZ, 2.0F, 1U);
		dispatch(
			a_waterEnabled,
			waterReady,
			waterHeightSRV.get(),
			waterDebugUAV.get(),
			kWaterDimension,
			capturedWaterMinimumHeight,
			capturedWaterMaximumHeight,
			1.0F,
			2U);
		ID3D11ShaderResourceView* nullSRV{};
		ID3D11UnorderedAccessView* nullUAV{};
		ID3D11Buffer* nullCB{};
		context->CSSetShaderResources(0, 1, &nullSRV);
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		context->CSSetConstantBuffers(0, 1, &nullCB);
		context->CSSetShader(nullptr, nullptr, 0);
	}

	void OrthographicHeightField::ClearShaderCache()
	{
		scrollCS = nullptr;
		regionGS = nullptr;
		captureVS = nullptr;
		capturePS = nullptr;
		waterTerrainVS = nullptr;
		waterCaptureVS = nullptr;
		waterCapturePS = nullptr;
		debugCS = nullptr;
		captureVSBlob = nullptr;
		inputLayouts.Clear();
	}

	void OrthographicHeightField::Reset() noexcept
	{
		waterSnapshotGeneration.fetch_add(1, std::memory_order_acq_rel);
		waterSnapshotTaskToken.store(0, std::memory_order_release);
		waterSystemSnapshot.store(
			std::shared_ptr<const WaterSystemSnapshot>{}, std::memory_order_release);
		resetPending.store(true, std::memory_order_release);
	}

	void OrthographicHeightField::ApplyPendingReset() noexcept
	{
		if (!resetPending.exchange(false, std::memory_order_acq_rel))
			return;
		lastWaterSnapshotRevision = 0;
		ready = false;
		waterReady = false;
		center = float2{};
		halfExtent = static_cast<float>(dimension) * kSolidWorldUnitsPerTexel * 0.5F;
		topZ = 0.0F;
		bottomZ = 0.0F;
		capturedTerrainCount = 0;
		capturedStaticCount = 0;
		capturedWaterSurfaceCount = 0;
		capturedWaterMinimumHeight = 0.0F;
		capturedWaterMaximumHeight = 0.0F;
		lastWorldspaceKey = 0;
		lastCellKey = 0;
		solidSceneKey = 0;
		lastBandCaptureFrame = 0;
		captureFrame = {};
		recaptureRequested = false;
		worldRootUnavailableLogged = false;
		waterCenter = float2{};
		waterHalfExtent = kExteriorHalfExtent;
		lastInterior = false;
		hasCaptureAnchor = false;
	}
}
