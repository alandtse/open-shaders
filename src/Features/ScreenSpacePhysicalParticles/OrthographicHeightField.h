#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Features/ScreenSpacePhysicalParticles/OrthographicHeightUpdate.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/GeometryCapture.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/Game.h"

#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>
#include <winrt/base.h>

namespace ScreenSpacePhysicalParticles
{
	class OrthographicHeightField final
	{
	public:
		static constexpr std::uint32_t kDefaultSolidDimension = 1024;
		static constexpr std::uint32_t kWaterDimension = 1024;
		static constexpr float kExteriorCellWidth = Util::ExteriorCellSize;
		static constexpr std::uint32_t kExteriorGridWidth = 3;
		static constexpr float kExteriorExtent = kExteriorCellWidth * kExteriorGridWidth;
		static constexpr float kExteriorHalfExtent = kExteriorExtent * 0.5F;
		static constexpr float kSolidWorldUnitsPerTexel = 4.0F;
		static constexpr float kVerticalRange = 8192.0F;
		static constexpr float kMissingHeight = Feature::HeightFieldOverlayContext{}.missingHeight;

		/** @brief Process-wide height field instance. */
		static OrthographicHeightField& GetSingleton() noexcept;

		/** @brief Creates the solid, water, occlusion and debug height resources. */
		void SetupResources();
		/** @brief Recaptures the solid, water and occlusion height fields for the current camera anchor. */
		void Capture(bool a_captureAllowed);
		/** @brief Refreshes the debug preview textures from the current capture. */
		void UpdateDebug(bool a_solidEnabled, bool a_waterEnabled, bool a_occlusionEnabled);
		/** @brief Drops the cached capture shaders. */
		void ClearShaderCache();
		/** @brief Requests a reset of the capture state on the render thread. */
		void Reset() noexcept;

		/** @brief True once a solid height capture exists. */
		[[nodiscard]] bool Ready() const noexcept { return ready && !resetPending.load(std::memory_order_acquire); }
		/** @brief Borrowed solid height field view; zero marks a missing surface. */
		[[nodiscard]] ID3D11ShaderResourceView* SRV() const noexcept { return heightSRV.get(); }
		/** @brief Borrowed debug view of the solid height field. */
		[[nodiscard]] ID3D11ShaderResourceView* DebugSRV() const noexcept { return debugSRV.get(); }
		/** @brief Terrain and static meshes before snow overlays. Borrow only within one capture frame. */
		[[nodiscard]] ID3D11ShaderResourceView* TransportBaseSRV() const noexcept { return baseHeightSRV.get(); }
		/** @brief LAND-only capture. Borrow only within one capture frame. */
		[[nodiscard]] ID3D11ShaderResourceView* TerrainSurveySRV() const noexcept { return terrainHeightSRV.get(); }
		/** @brief Borrowed overhead surface height view. */
		[[nodiscard]] ID3D11ShaderResourceView* OcclusionSRV() const noexcept { return occlusionSRV.get(); }
		/** @brief Borrowed debug view of the overhead surface field. */
		[[nodiscard]] ID3D11ShaderResourceView* OcclusionDebugSRV() const noexcept { return occlusionDebugSRV.get(); }
		/** @brief Highest overhead surface in the capture. */
		[[nodiscard]] float OcclusionTopZ() const noexcept { return occlusionTopZ; }
		/** @brief True once a water height capture exists. */
		[[nodiscard]] bool WaterReady() const noexcept { return waterReady && !resetPending.load(std::memory_order_acquire); }
		/** @brief Borrowed water height view. */
		[[nodiscard]] ID3D11ShaderResourceView* WaterSRV() const noexcept { return waterHeightSRV.get(); }
		/** @brief Borrowed debug view of the water height field. */
		[[nodiscard]] ID3D11ShaderResourceView* WaterDebugSRV() const noexcept { return waterDebugSRV.get(); }
		/** @brief World-space center of the solid capture. */
		[[nodiscard]] float2 Center() const noexcept { return center; }
		/** @brief World-space width of the solid capture. */
		[[nodiscard]] float Extent() const noexcept { return halfExtent * 2.0F; }
		/** @brief World-space half-width of the solid capture. */
		[[nodiscard]] float HalfExtent() const noexcept { return halfExtent; }
		/** @brief World-space distance from the player that the next solid capture covers wherever its center snaps. */
		[[nodiscard]] static float NextCaptureReach() noexcept;
		/** @brief World units covered by one solid texel. */
		[[nodiscard]] float TexelSize() const noexcept { return Extent() / static_cast<float>(dimension); }
		/** @brief World-space center of the water capture. */
		[[nodiscard]] float2 WaterCenter() const noexcept { return waterCenter; }
		/** @brief World-space half-width of the water capture. */
		[[nodiscard]] float WaterHalfExtent() const noexcept { return waterHalfExtent; }
		/** @brief World units covered by one water texel. */
		[[nodiscard]] float WaterTexelSize() const noexcept
		{
			return waterHalfExtent * 2.0F / static_cast<float>(kWaterDimension);
		}
		/** @brief World Z of the top of the capture volume. */
		[[nodiscard]] float TopZ() const noexcept { return topZ; }
		/** @brief Texels per axis of the solid capture. */
		[[nodiscard]] std::uint32_t Dimension() const noexcept { return dimension; }
		/** @brief Texels per axis of the water capture. */
		[[nodiscard]] std::uint32_t WaterDimension() const noexcept { return kWaterDimension; }
		/** @brief Landscape geometries recorded by the last solid capture. */
		[[nodiscard]] std::uint32_t CapturedTerrainCount() const noexcept { return capturedTerrainCount; }
		/** @brief Static-mesh geometries recorded by the last solid capture. */
		[[nodiscard]] std::uint32_t CapturedStaticCount() const noexcept { return capturedStaticCount; }
		/** @brief Water surfaces recorded by the last water capture. */
		[[nodiscard]] std::uint32_t CapturedWaterSurfaceCount() const noexcept { return capturedWaterSurfaceCount; }
		/** @brief Lowest captured water height. */
		[[nodiscard]] float CapturedWaterMinimumHeight() const noexcept { return capturedWaterMinimumHeight; }
		/** @brief Highest captured water height. */
		[[nodiscard]] float CapturedWaterMaximumHeight() const noexcept { return capturedWaterMaximumHeight; }
		/** @brief True while a manual recapture is pending. */
		[[nodiscard]] bool RecaptureRequested() const noexcept { return recaptureRequested; }
		/** @brief Asks for the next frame's captures while no particle needs them; ask again every frame they are needed. */
		void RequestCapture() noexcept { captureRequested = true; }
		/** @brief True when a caller asked for this frame's captures. */
		[[nodiscard]] bool CaptureRequested() const noexcept { return captureRequested; }
		/** @brief Returns CaptureRequested and withdraws the request. */
		[[nodiscard]] bool TakeCaptureRequest() noexcept { return std::exchange(captureRequested, false); }
		/** @brief Full solid captures since the last reset. */
		[[nodiscard]] std::uint64_t FullCaptureCount() const noexcept { return fullCaptureCount; }
		/** @brief Scroll captures since the last reset. */
		[[nodiscard]] std::uint64_t ScrollCaptureCount() const noexcept { return scrollCaptureCount; }

	private:
		OrthographicHeightField() = default;

		struct alignas(16) CaptureCB
		{
			float4 worldRow0{};
			float4 worldRow1{};
			float4 worldRow2{};
			float2 center{};
			float halfExtent{};
			float captureTopZ{};
			float captureBottomZ{};
			float occlusionTopZ{};
			float occlusionBottomZ{};
			float pad{};
		};
		STATIC_ASSERT_ALIGNAS_16(CaptureCB);
		static_assert(sizeof(CaptureCB) == 80);

		struct alignas(16) DebugCB
		{
			float bottomZ{};
			float topZ{};
			float missingHeight{};
			float previewMode{};
		};
		STATIC_ASSERT_ALIGNAS_16(DebugCB);
		static_assert(sizeof(DebugCB) == 16);

		struct alignas(16) WaterSurfaceGPU
		{
			float2 minimum{};
			float2 maximum{};
			float height{};
			float3 pad{};
		};
		STATIC_ASSERT_ALIGNAS_16(WaterSurfaceGPU);
		static_assert(sizeof(WaterSurfaceGPU) == 32);

		static constexpr std::size_t kMaximumWaterSurfaces = 512;

		struct WaterSystemSnapshot
		{
			std::uint64_t generation{};
			std::uint64_t revision{};
			std::uint32_t worldspaceKey{};
			std::uint32_t cellKey{};
			bool interior{};
			std::vector<WaterSurfaceGPU> surfaces;
		};

		struct CaptureContext
		{
			RE::TESObjectCELL* cell{};
			RE::TESWorldSpace* worldspace{};
			std::uint32_t worldspaceKey{};
			std::uint32_t cellKey{};
			bool interior{};
			std::uint32_t frame{};
			RE::NiPoint3 playerPosition{};
			bool manualRecapture{};
			std::uint32_t sceneKey{};
			float2 nextCenter{};
			float nextTop{};
			OrthographicHeightUpdate update{};
			RE::NiAVObject* solidWorldRoot{};
			bool captureSolid{};
			std::shared_ptr<const WaterSystemSnapshot> waterSnapshot{};
			bool waterSnapshotMatches{};
			bool captureWater{};
			std::int32_t centerCellX{};
			std::int32_t centerCellY{};
			std::array<RE::TESObjectCELL*, kExteriorGridWidth * kExteriorGridWidth> capturedCells{};
			std::size_t capturedCellCount{};
			bool captureTruncated{};
			bool waterTerrainCaptureTruncated{};
			std::array<WaterSurfaceGPU, kMaximumWaterSurfaces> waterSurfaces{};
			std::uint32_t waterSurfaceCount{};
			float waterMinimumHeight{ std::numeric_limits<float>::max() };
			float waterMaximumHeight{ std::numeric_limits<float>::lowest() };
			bool waterCaptureTruncated{};
		};

		/** @brief Creates solid height, occlusion, scratch textures, and update constant buffer. */
		void SetupSolidHeightResources(ID3D11Device* a_device);
		/** @brief Creates water height render target and terrain depth textures. */
		void SetupWaterResources(ID3D11Device* a_device);
		/** @brief Creates debug visualization textures and views for solid, occlusion, and water fields. */
		void SetupDebugResources(ID3D11Device* a_device);
		/** @brief Creates water surface structured buffer, pipeline states, and capture/debug constant buffers. */
		void SetupCapturePipelineResources(ID3D11Device* a_device);
		/** @brief Evaluates capture preconditions, recentering, and solid/water capture readiness. */
		bool PrepareCapture(bool a_captureAllowed, CaptureContext& a_context);
		/** @brief True when nothing inside a_bound can change the texels this solid capture redraws. */
		[[nodiscard]] bool MissesSolidCapture(const CaptureContext& a_context, const RE::NiBound& a_bound) const noexcept;
		/** @brief Evaluates and records a solid height capture geometry candidate if inside dirty bounds. */
		RE::BSVisit::BSVisitControl CollectSolidCandidate(CaptureContext& a_context, RE::BSGeometry* a_geometry);
		/** @brief Evaluates and records a landscape geometry candidate for water terrain depth capture. */
		RE::BSVisit::BSVisitControl CollectWaterTerrainCandidate(CaptureContext& a_context, RE::BSGeometry* a_geometry);
		/** @brief Updates capture anchors and collects solid and terrain geometry candidates. */
		void CollectGeometryCandidates(CaptureContext& a_context);
		/** @brief Collects and filters exterior and snapshot water surfaces into GPU upload buffers. */
		void PrepareWaterSurfaces(CaptureContext& a_context);
		/** @brief Dispatches scroll update and renders solid height and occlusion geometry on the GPU. */
		void CaptureSolidGPU(const CaptureContext& a_context);
		/** @brief Renders terrain depth and water surface quads into the water height field. */
		void CaptureWaterGPU(const CaptureContext& a_context);
		/** @brief Clears candidate scratch containers and logs capture safety cap warnings. */
		void FinishCapture(const CaptureContext& a_context);
		/** @brief Rebuilds solid height from the clean base capture and applies active feature height overlays. */
		void ApplySolidOverlays(bool a_capturedSolid);
		void EnsureShaders();
		void ApplyPendingReset() noexcept;
		[[nodiscard]] static std::uint32_t RequestedDimension() noexcept;
		[[nodiscard]] static constexpr float CenterStep(std::uint32_t a_dimension) noexcept { return std::max(a_dimension / 128U, 1U) * kSolidWorldUnitsPerTexel; }
		void QueueWaterSystemSnapshot();
		void BuildWaterSystemSnapshot(std::uint64_t a_generation);
		bool DrawGeometry(
			RE::BSGeometry* a_geometry,
			float2 a_center,
			float a_halfExtent,
			float a_topZ,
			float a_bottomZ);

		std::unique_ptr<ConstantBuffer> captureCB;
		std::unique_ptr<ConstantBuffer> debugCB;
		std::unique_ptr<ConstantBuffer> updateCB;
		winrt::com_ptr<ID3D11UnorderedAccessView> heightUAV, occlusionUAV, terrainHeightUAV;
		winrt::com_ptr<ID3D11Texture2D> scratchHeight, scratchOcclusion, scratchTerrain;
		winrt::com_ptr<ID3D11RenderTargetView> scratchHeightRTV, scratchOcclusionRTV, scratchTerrainRTV;
		winrt::com_ptr<ID3D11ShaderResourceView> scratchHeightSRV, scratchOcclusionSRV, scratchTerrainSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> scratchHeightUAV, scratchOcclusionUAV, scratchTerrainUAV;
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11ComputeShader> scrollCS;
		winrt::com_ptr<ID3D11GeometryShader> regionGS;
		winrt::com_ptr<ID3D11Texture2D> heightTexture;
		winrt::com_ptr<ID3D11RenderTargetView> heightRTV;
		winrt::com_ptr<ID3D11ShaderResourceView> heightSRV;
		winrt::com_ptr<ID3D11Texture2D> baseHeightTexture;
		winrt::com_ptr<ID3D11ShaderResourceView> baseHeightSRV;
		winrt::com_ptr<ID3D11Texture2D> terrainHeightTexture;
		winrt::com_ptr<ID3D11RenderTargetView> terrainHeightRTV;
		winrt::com_ptr<ID3D11ShaderResourceView> terrainHeightSRV;
		winrt::com_ptr<ID3D11Texture2D> occlusionTexture;
		winrt::com_ptr<ID3D11RenderTargetView> occlusionRTV;
		winrt::com_ptr<ID3D11ShaderResourceView> occlusionSRV;
		winrt::com_ptr<ID3D11Texture2D> occlusionDebugTexture;
		winrt::com_ptr<ID3D11UnorderedAccessView> occlusionDebugUAV;
		winrt::com_ptr<ID3D11ShaderResourceView> occlusionDebugSRV;
		winrt::com_ptr<ID3D11Texture2D> debugTexture;
		winrt::com_ptr<ID3D11UnorderedAccessView> debugUAV;
		winrt::com_ptr<ID3D11ShaderResourceView> debugSRV;
		winrt::com_ptr<ID3D11Texture2D> waterHeightTexture;
		winrt::com_ptr<ID3D11RenderTargetView> waterHeightRTV;
		winrt::com_ptr<ID3D11ShaderResourceView> waterHeightSRV;
		winrt::com_ptr<ID3D11Texture2D> waterTerrainDepthTexture;
		winrt::com_ptr<ID3D11DepthStencilView> waterTerrainDepthDSV;
		winrt::com_ptr<ID3D11Texture2D> waterDebugTexture;
		winrt::com_ptr<ID3D11UnorderedAccessView> waterDebugUAV;
		winrt::com_ptr<ID3D11ShaderResourceView> waterDebugSRV;
		winrt::com_ptr<ID3D11VertexShader> captureVS;
		winrt::com_ptr<ID3D11PixelShader> capturePS;
		winrt::com_ptr<ID3D11VertexShader> waterTerrainVS;
		winrt::com_ptr<ID3D11VertexShader> waterCaptureVS;
		winrt::com_ptr<ID3D11PixelShader> waterCapturePS;
		winrt::com_ptr<ID3D11ComputeShader> debugCS;
		winrt::com_ptr<ID3DBlob> captureVSBlob;
		winrt::com_ptr<ID3D11Buffer> waterSurfaceBuffer;
		winrt::com_ptr<ID3D11ShaderResourceView> waterSurfaceSRV;
		winrt::com_ptr<ID3D11BlendState> maxBlendState;
		winrt::com_ptr<ID3D11DepthStencilState> waterDepthState;
		winrt::com_ptr<ID3D11RasterizerState> rasterizerState;
		Utils::CaptureInputLayouts inputLayouts{ "SSPP::HeightCaptureInputLayout" };
		std::vector<RE::NiPointer<RE::BSGeometry>> solidCandidateScratch;
		ankerl::unordered_dense::set<RE::BSGeometry*> solidSeenScratch;
		std::vector<RE::NiPointer<RE::BSGeometry>> waterTerrainCandidateScratch;
		ankerl::unordered_dense::set<RE::BSGeometry*> waterTerrainSeenScratch;
		std::vector<WaterSurfaceGPU> waterCandidateScratch;

		float2 center{};
		float halfExtent{ kDefaultSolidDimension * kSolidWorldUnitsPerTexel * 0.5F };
		float2 waterCenter{};
		float waterHalfExtent{ kExteriorHalfExtent };
		std::uint32_t dimension{ kDefaultSolidDimension };
		float topZ{};
		float bottomZ{};
		float occlusionTopZ{};
		float occlusionBottomZ{};
		std::uint32_t capturedTerrainCount{};
		std::uint32_t capturedStaticCount{};
		std::uint32_t capturedWaterSurfaceCount{};
		float capturedWaterMinimumHeight{};
		float capturedWaterMaximumHeight{};
		std::uint32_t lastWorldspaceKey{};
		std::uint32_t lastCellKey{};
		std::uint32_t solidSceneKey{};
		std::uint32_t lastBandCaptureFrame{};
		std::uint64_t fullCaptureCount{}, scrollCaptureCount{};
		Util::FrameChecker captureFrame;
		bool lastInterior{};
		bool hasCaptureAnchor{};
		bool recaptureRequested{};
		bool captureRequested{};
		bool worldRootUnavailableLogged{};
		bool ready{};
		bool waterReady{};
		bool heightOverlayApplied{};
		std::uint32_t lastOverlayFrame{};
		std::atomic_bool resetPending{};
		std::atomic<std::shared_ptr<const WaterSystemSnapshot>> waterSystemSnapshot{};
		std::atomic<std::uint64_t> waterSnapshotGeneration{};
		std::atomic<std::uint64_t> waterSnapshotSequence{};
		std::atomic<std::uint64_t> waterSnapshotTaskToken{};
		std::uint64_t lastWaterSnapshotRevision{};
	};
}
