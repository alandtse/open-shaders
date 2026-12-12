#pragma once

#include "Buffer.h"
#include "RE/N/NiSmartPointer.h"
#include "Utils/GeometryCapture.h"

#include <ankerl/unordered_dense.h>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>
#include <winrt/base.h>

namespace RE
{
	class BSGeometry;
	class TESWorldSpace;
}

namespace ScreenSpacePhysicalParticles
{
	/** @brief Captures world-unit radial distance to the first static surface in six directions around the camera. */
	class RadialDepthCubemap final
	{
	public:
		static constexpr std::uint32_t kDefaultDimension = 256;
		static constexpr float kDefaultRange = 4096.0F;
		static constexpr float kNearPlane = 1.0F;

		/** @brief Process-wide cubemap instance. */
		static RadialDepthCubemap& GetSingleton() noexcept;

		/** @brief Creates the depth array, radial array and debug resources. */
		void SetupResources();
		/** @brief Recaptures the six depth faces and converts them to radial distances. */
		void Capture(bool a_captureAllowed);
		/** @brief Refreshes the debug visualization from the current capture. */
		void UpdateDebug(bool a_enabled);
		/** @brief Requests a reset of the capture state on the render thread. */
		void Reset() noexcept;
		/** @brief Drops the cached capture shaders. */
		void ClearShaderCache();

		/** @brief True once a radial capture exists. */
		[[nodiscard]] bool Ready() const noexcept { return ready; }
		/** @brief Borrowed radial distance array; zero marks a missing surface. */
		[[nodiscard]] ID3D11ShaderResourceView* SRV() const noexcept
		{
			return radialArraySRV.get();
		}
		/** @brief Borrowed debug view of the radial array. */
		[[nodiscard]] ID3D11ShaderResourceView* DebugSRV() const noexcept
		{
			return debugSRV.get();
		}
		/** @brief Texels per cubemap face. */
		[[nodiscard]] std::uint32_t Dimension() const noexcept { return dimension; }
		/** @brief World-unit capture radius. */
		[[nodiscard]] float Range() const noexcept { return range; }
		/** @brief World-space origin the current capture was rendered from. */
		[[nodiscard]] float3 Origin() const noexcept { return origin; }
		/** @brief World-space actor position the current capture was anchored to. */
		[[nodiscard]] float3 CaptureActorPosition() const noexcept
		{
			return captureActorPosition;
		}
		/** @brief True while a manual recapture is pending. */
		[[nodiscard]] bool RecaptureRequested() const noexcept
		{
			return recaptureRequested;
		}
		/** @brief Geometries drawn by the last capture. */
		[[nodiscard]] std::uint32_t CapturedGeometryCount() const noexcept
		{
			return capturedGeometryCount;
		}
		/** @brief Landscape geometries drawn by the last capture. */
		[[nodiscard]] std::uint32_t CapturedTerrainCount() const noexcept
		{
			return capturedTerrainCount;
		}
		/** @brief Static-mesh geometries drawn by the last capture. */
		[[nodiscard]] std::uint32_t CapturedStaticCount() const noexcept
		{
			return capturedStaticCount;
		}
		/** @brief Frame of the most recent capture. */
		[[nodiscard]] std::uint32_t LastCaptureFrame() const noexcept
		{
			return lastCaptureFrame;
		}

	private:
		RadialDepthCubemap() = default;

		struct alignas(16) CaptureCB
		{
			float4 worldRow0{};
			float4 worldRow1{};
			float4 worldRow2{};
			float nearPlane{ kNearPlane };
			float farPlane{ kDefaultRange };
			float2 pad{};
		};
		STATIC_ASSERT_ALIGNAS_16(CaptureCB);
		static_assert(sizeof(CaptureCB) == 64);

		struct alignas(16) DebugCB
		{
			float maximumDistance{ kDefaultRange };
			float3 pad{};
		};
		STATIC_ASSERT_ALIGNAS_16(DebugCB);
		static_assert(sizeof(DebugCB) == 16);

		void EnsureShaders();
		bool DrawGeometry(RE::BSGeometry* a_geometry);
		/**
		 * @brief Gathers scene geometries within radial range into the capture scratch lists; returns false when the world root is unavailable.
		 */
		bool CollectCaptureCandidates(bool a_interior, RE::TESWorldSpace* a_worldspace, bool& a_captureTruncated);
		/**
		 * @brief Binds the radial cube capture pipeline and draws every collected candidate into the hardware depth array.
		 */
		void RenderDepthFaces(ID3D11DeviceContext* a_context);

		std::unique_ptr<ConstantBuffer> captureCB;
		std::unique_ptr<ConstantBuffer> debugCB;

		winrt::com_ptr<ID3D11Texture2D> hardwareDepthTexture;
		winrt::com_ptr<ID3D11DepthStencilView> hardwareDepthDSV;
		winrt::com_ptr<ID3D11ShaderResourceView> hardwareDepthArraySRV;

		winrt::com_ptr<ID3D11Texture2D> radialTexture;
		winrt::com_ptr<ID3D11ShaderResourceView> radialCubeSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> radialArraySRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> radialArrayUAV;

		winrt::com_ptr<ID3D11Texture2D> debugTexture;
		winrt::com_ptr<ID3D11ShaderResourceView> debugSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> debugUAV;

		winrt::com_ptr<ID3D11VertexShader> captureVS;
		winrt::com_ptr<ID3D11GeometryShader> captureGS;
		winrt::com_ptr<ID3D11ComputeShader> depthToRadialCS;
		winrt::com_ptr<ID3D11ComputeShader> debugCS;
		winrt::com_ptr<ID3DBlob> captureVSBlob;
		winrt::com_ptr<ID3D11DepthStencilState> captureDepthState;
		winrt::com_ptr<ID3D11RasterizerState> captureRasterizerState;
		Utils::CaptureInputLayouts inputLayouts{ "SSPP::RadialCaptureInputLayout" };
		std::vector<RE::NiPointer<RE::BSGeometry>> candidateScratch;
		ankerl::unordered_dense::set<RE::BSGeometry*> seenScratch;

		float3 origin{};
		float3 captureActorPosition{};
		float range{ kDefaultRange };
		std::uint32_t dimension{ kDefaultDimension };
		std::uint32_t capturedGeometryCount{};
		std::uint32_t capturedTerrainCount{};
		std::uint32_t capturedStaticCount{};
		std::uint64_t capturedFrames{};
		std::uint32_t lastCaptureFrame{ std::numeric_limits<std::uint32_t>::max() };
		std::uint32_t lastEvaluatedFrame{ std::numeric_limits<std::uint32_t>::max() };
		std::uint32_t lastWorldspaceKey{};
		std::uint32_t lastCellKey{};
		bool lastInterior{};
		bool hasCaptureContext{};
		bool recaptureRequested{};
		bool ready{};
	};
}
