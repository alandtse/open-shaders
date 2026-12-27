#pragma once

#include "Buffer.h"
#include "Utils/AsyncShaderSet.h"
#include "WindFieldLayout.h"

#include <array>
#include <cstdint>
#include <memory>

namespace ScreenSpacePhysicalParticles
{
	class VoxelClipmap final
	{
	public:
		static constexpr std::uint32_t kCascadeCount = kWindCascadeCount;
		// SM5's 32 KiB shared-memory limit (2 * 4096 floats) caps dense pressure grids at 20x20x10 (4000 cells).
		static constexpr std::uint32_t kMaximumDimension = 20;
		static constexpr std::uint32_t kMaximumHeight = 10;
		static constexpr std::uint32_t kMinimumDimension = 8;
		static constexpr std::uint32_t kMinimumHeight = 1;
		static constexpr float kMinimumCellSize = 8.0F;
		static constexpr float kMaximumCellSize = 4096.0F;
		static constexpr float kMinimumDebugOpacity = 0.02F;
		static constexpr float kMaximumDebugOpacity = 0.8F;

		struct CascadeInfo
		{
			float3 origin{};
			float cellSize{};
			std::uint32_t dimension{ 32 };
			std::uint32_t height{ 8 };
		};

		struct Settings
		{
			std::array<float, kCascadeCount> cellSizes{ 79.0F, 173.0F, 762.0F, 1524.0F };
			std::array<std::uint32_t, kCascadeCount> dimensions{ 8U, 20U, 20U, 20U };
			std::array<std::uint32_t, kCascadeCount> heights{ 2U, 5U, 10U, 10U };
			bool debug{};
			float debugOpacity{ 0.18F };
		} settings;

		/** @brief Grid width the settings request for a cascade, after fitting outer cascades. */
		[[nodiscard]] std::uint32_t RequestedDimension(std::uint32_t a_index) const noexcept;
		/** @brief Grid height the settings request for a cascade. */
		[[nodiscard]] std::uint32_t RequestedHeight(std::uint32_t a_index) const noexcept;
		/** @brief Clamps every cascade's cell size, dimension and height to their supported ranges. */
		void NormalizeSettings() noexcept;

		struct CaptureStats
		{
			std::uint32_t dirtyVoxels{};
		};

		/** @brief Creates the cascade volumes and debug pipeline. */
		void SetupResources();
		/** @brief Recaptures the boundary occupancy around the player from the current depth buffer. */
		void UpdateFromDepth(float3 a_playerPosition, std::uint32_t a_frame);
		/** @brief Clears the boundary volumes and capture state. */
		void Reset() noexcept;
		/** @brief Drops the cached boundary and debug shaders. */
		void ClearShaderCache();
		/** @brief Draws the boundary occupancy for the selected cascade. */
		void DrawDebug(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo);
		/** @brief Draws the solved wind field as world-space arrows. */
		void DrawForceDebug(
			const std::array<ID3D11ShaderResourceView*, kCascadeCount>& a_velocities,
			const std::array<CascadeInfo, kCascadeCount>& a_cascades,
			float a_opacity, float a_maxSpeed, ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo);

		/** @brief True once the boundary volumes exist. */
		[[nodiscard]] bool Ready() const noexcept { return ready; }
		/** @brief The mapping of one boundary cascade. */
		[[nodiscard]] const CascadeInfo& Cascade(std::uint32_t a_index) const noexcept { return cascades[a_index]; }
		/** @brief Borrowed boundary occupancy view for one cascade. */
		[[nodiscard]] ID3D11ShaderResourceView* SRV(std::uint32_t a_index) const noexcept { return srvs[a_index].get(); }
		/** @brief Increments on every boundary recapture. */
		[[nodiscard]] std::uint64_t Revision() const noexcept { return revision; }
		/** @brief Frame of the most recent boundary recapture. */
		[[nodiscard]] std::uint32_t LastBoundaryFrame() const noexcept { return lastCaptureFrames[0]; }
		/** @brief Per-cascade capture counters for the diagnostics page. */
		[[nodiscard]] const CaptureStats& CascadeDiagnostics(std::uint32_t a_index) const noexcept { return cascadeStats[a_index]; }
		/** @brief Bytes one cascade's occupancy volume occupies. */
		static constexpr std::uint64_t kBytesPerCell = sizeof(std::uint32_t);

		[[nodiscard]] std::uint64_t AllocatedBytesPerCascade(std::uint32_t a_index) const noexcept
		{
			const auto n = allocatedDimensions[a_index];
			return static_cast<std::uint64_t>(n) * n * allocatedHeights[a_index] * kBytesPerCell;
		}

	private:
		struct alignas(16) BoundaryCB
		{
			float3 origin{};
			float cellSize{};
			std::uint32_t dimension{}, sceneAvailable{}, heightAvailable{}, height{};
			float2 heightCenter{};
			float heightHalfExtent{}, heightTexelSize{};
			float3 radialOrigin{};
			float radialRange{};
		};
		static_assert(sizeof(BoundaryCB) == 64);
		struct alignas(16) DebugCB
		{
			float3 origin{};
			float cellSize{};
			float3 finerOrigin{};
			float finerExtent{};
			float opacity{};
			float inverseMaxSpeed{};
			std::uint32_t mode{};
			std::uint32_t cascade{};
			float2 viewportSize{};
			float finerHeight{}, padding{};
		};
		STATIC_ASSERT_ALIGNAS_16(DebugCB);
		void EnsureShaders();
		void EnsureVolume(std::uint32_t a_index, std::uint32_t a_dimension, std::uint32_t a_height);
		void DrawDebugInternal(
			const std::array<ID3D11ShaderResourceView*, kCascadeCount>& a_sources,
			const std::array<CascadeInfo, kCascadeCount>& a_cascades,
			float a_opacity, float a_maxSpeed, bool a_force, ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo);

		std::array<CascadeInfo, kCascadeCount> cascades{};
		std::array<std::uint32_t, kCascadeCount> allocatedDimensions{};
		std::array<std::uint32_t, kCascadeCount> allocatedHeights{};
		std::array<std::uint32_t, kCascadeCount> lastCaptureFrames{};
		std::array<winrt::com_ptr<ID3D11Texture3D>, kCascadeCount> textures;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kCascadeCount> srvs;
		std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kCascadeCount> uavs;
		std::unique_ptr<ConstantBuffer> boundaryCB;
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11ComputeShader> boundaryCS;
		std::unique_ptr<ConstantBuffer> debugCB;
		winrt::com_ptr<ID3D11VertexShader> debugVS;
		winrt::com_ptr<ID3D11GeometryShader> debugGS;
		winrt::com_ptr<ID3D11PixelShader> debugPS;
		winrt::com_ptr<ID3D11RasterizerState> debugRasterizer;
		winrt::com_ptr<ID3D11DepthStencilState> debugDepthState;
		winrt::com_ptr<ID3D11BlendState> debugBlendState;
		std::uint64_t revision{};
		std::array<CaptureStats, kCascadeCount> cascadeStats{};
		bool ready{};
	};
}
