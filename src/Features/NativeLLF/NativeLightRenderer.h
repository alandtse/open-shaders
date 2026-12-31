#pragma once

#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "Buffer.h"
#include "Features/DX12/DX12NativeClusters.h"
#include "Features/DX12/IlluminationFireLighting.h"
#include "Features/DX12/IlluminationSettings.h"
#include "Utils/ClusteredLightData.h"
#include "Utils/Game.h"
#include "Utils/LastUpload.h"

#include <DirectXPackedVector.h>
#include <array>
#include <memory>

namespace NativeLLF
{
	struct Frame;

	/** @brief Publish the receiver grid and material controls independently of local light availability. */
	inline void SetIllumination(ClusteredLighting::PerFrame& frame, const DX12::IlluminationSettings& settings)
	{
		constexpr float kUseRasterWater = -1.0f;
		frame.IlluminationScale = 1;
		frame.WaterReflectionStrength = settings.enableReflections && settings.waterReflections ? settings.waterReflectionStrength : kUseRasterWater;
		const float minimumGloss = settings.MinimumReflectionGloss(DX12::WorkloadBudget().AppliedPressure());
		frame.ReflectionControls = DirectX::PackedVector::XMHALF2(settings.reflectionGlossiness, minimumGloss).v;
	}

	/** @brief Owns native clustered-light delivery and per-geometry scene lighting. */
	class LightingRenderer
	{
	public:
		/** @brief Installs geometry lighting hooks. */
		void InstallHooks();
		/** @brief Creates the clustered light buffers and views. */
		void SetupResources();
		/** @brief Publishes native light data before the first lighting draw. */
		void Prepass();
		/** @brief Requests world-space clusters for the current inventory. */
		void PrepareClusters();
		/** @brief Resets renderer publications and uploads. */
		void Reset();
		/** @brief Clears the published cluster resource. */
		void ResetClusterPublication() { clusters.Reset(); }
		/** @brief Returns the completed cluster resource for an inventory. */
		DX12Native::ClusterResource GetCompletedClusterResource(const Frame& inventory) const { return clusters.GetCompletedResource(inventory); }
		/** @brief Returns diagnostic cluster status JSON. */
		json GetClusterStatus() const { return clusters.GetStatus(); }
		/** @brief Reports whether sun-lit hair shading is requested. */
		bool SunLitHairEnabled() const { return common.SunLitHair != 0; }

		/** @brief Retain the completed world pass's emitters for the next opaque pass. */
		void RecordFire(std::span<const DX12::FireSource> sources);
		/** @brief Drop light associations when their world or shader set is discarded. */
		void ClearFire() { fire = {}; }
		/** @brief Retrieve the same emission multiplier as the direct light buffer for a matching inventory. */
		[[nodiscard]] float EmissionGain(uint32_t frame, uint64_t revision, size_t index) const
		{
			return frame == publishedFrame && revision == publishedInventoryRevision && index < gains.size() ? gains[index] : 1.0f;
		}

		/** @brief Pin the raster inventory selected for the first opaque material. */
		std::shared_ptr<const Frame> DirectInventory(uint32_t frame) const;
		/** @brief Returns the common per-frame light buffer data. */
		ClusteredLighting::PerFrame GetCommonBufferData() const { return common; }
		/** @brief Returns the clustered light shader resource views for the published frame. */
		std::array<ID3D11ShaderResourceView*, 3> GetClusterViews() const;

	private:
		void BeginGeometry(RE::BSRenderPass* pass);
		void PopulateGeometry(RE::BSRenderPass* pass);
		void EndGeometry(RE::BSRenderPass* pass);
		bool PublishLights(uint32_t frame);

		ClusteredLighting::PerFrame common{ .SunLitHair = 1u, .TexelSizedSunShadows = 1u, .SmoothSunShadowEdges = 1u };
		ClusteredLighting::NativeStrictLightDataCB geometry{};
		Util::LastUpload<ClusteredLighting::NativeStrictLightDataCB> uploadedGeometry;
		DX12Native::NativeClusters clusters;
		std::unique_ptr<Buffer> lightBuffer, clusterMetadataBuffer;
		std::unique_ptr<ConstantBuffer> geometryBuffer;
		std::shared_ptr<const Frame> geometryInventory, publishedLights;
		DX12::FireLighting fire;
		std::vector<float> gains;
		std::vector<ClusteredLighting::NativeLightData> litRecords;
		uint64_t uploadedRasterRevision = 0;
		uint64_t publishedInventoryRevision = 0;
		DX12Native::RasterClusterMetadata uploadedClusterMetadata{};
		std::array<RE::NiPoint3, 2> worldEye{};
		Util::FrameChecker geometryFrame;
		uint32_t publishedFrame = UINT32_MAX, visibilityAttemptFrame = UINT32_MAX;
		[[maybe_unused]] uint64_t alignmentPadding = 0;  // Complete the renderer's 16-byte alignment without implicit tail padding.
	};

	/** @brief Returns the singleton lighting renderer. */
	LightingRenderer& GetRenderer();
}
