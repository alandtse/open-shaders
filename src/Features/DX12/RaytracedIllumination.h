#pragma once

#include "DirectLighting.h"
#include "Utils/AsyncShaderSet.h"

#include <array>
#include <atomic>
#include <d3d11_4.h>
#include <memory>

struct GraphicsBackend;
namespace globals
{
	struct FrameBuffer;
}
namespace DX12
{
	struct IlluminationSettings;
}

namespace DX12Native
{
	struct TopLevel;
	struct ShadowMaskFrame;
	struct CharacterCasterFrame;
	struct CutoutSet;

	/** @brief World G-buffer and its active render extent at the deferred handoff. */
	struct IlluminationInputs
	{
		ID3D11ShaderResourceView* main;
		ID3D11ShaderResourceView* normalGloss;
		ID3D11ShaderResourceView* reflectance;
		ID3D11ShaderResourceView* controls;
		ID3D11ShaderResourceView* motion;
		ID3D11ShaderResourceView* albedo;
		ID3D11ShaderResourceView* masks;
		ID3D11ShaderResourceView* masks2;
		ID3D11ShaderResourceView* specular;
		ID3D11ShaderResourceView* receiverDepth = nullptr;
		UINT width = 0, height = 0;
		std::shared_ptr<const CutoutSet> cutouts;
		LampClearances clearances;
		const DirectLightingPass* visibility = nullptr;
		const globals::FrameBuffer* camera = nullptr;
		std::shared_ptr<const ShadowMaskFrame> primary;
	};

	/** @brief Reconstructed lighting for the deferred and water composites. */
	struct IlluminationOutputs
	{
		ID3D11ShaderResourceView* diffuse = nullptr;
		ID3D11ShaderResourceView* specular = nullptr;
		ID3D11ShaderResourceView* receivers = nullptr;
		bool forwardGI = false;
		ID3D11ShaderResourceView* opacity = nullptr;

		/** @brief Publish this frame's water result or explicitly unbind it. */
		void BindWater() const;
		/** @brief Publish this frame's diffuse GI for surfaces drawn after the composite, or explicitly unbind it. */
		void BindForward() const;
	};

	/** @brief Trace indirect light for the raster G-buffer using the existing shadow scene. */
	class IlluminationPass
	{
	public:
		~IlluminationPass();
		/** @brief Queue the raster receiver shader with the startup FXC batch. */
		void PrepareShader();
		void ClearShader();
		/** @brief Share RT receiver and screen-only AO settings with the raster composite. */
		ID3D11ShaderResourceView* Controls(const DX12::IlluminationSettings& settings, bool coverage);
		/** @brief Release the cache and retire in-flight work after a scene or shader reset. */
		void Reset();
		/** @brief Release finished submissions before the shadow caster pool picks its next slot. */
		void RetireCompleted();
		/** @brief Check whether the prepared physical pass can take direct lighting without reserving a slot or waiting. */
		[[nodiscard]] bool CanOwnDirect(const ShadowMaskFrame& primary, const DX12::IlluminationSettings& settings) const;
		/** @brief Queue the opaque receiver snapshot and the DXR pass. */
		bool Submit(const GraphicsBackend&, const IlluminationInputs&, const DX12::IlluminationSettings&,
			std::shared_ptr<const TopLevel>, std::shared_ptr<const CharacterCasterFrame>);
		/** @brief Order the deferred composite after the GPU writes without waiting on the CPU. */
		IlluminationOutputs Acquire();
		/** @brief A failed queue signal or wait leaves the primary texture unsafe for D3D11 until reset. */
		bool Failed() const { return failed; }
		/** @brief Signals reconstructed by the main filter on the last submission. */
		uint32_t ReconstructionMask() const { return reconstructed.load(std::memory_order_relaxed); }
		/** @brief Requested signals that needed the compact filter or a spatial resolve. */
		uint32_t FallbackMask() const { return fallback.load(std::memory_order_relaxed); }

	private:
		struct Resources;
		winrt::com_ptr<ID3D11ComputeShader> prepare;
		winrt::com_ptr<ID3D11Texture2D> controls;
		winrt::com_ptr<ID3D11ShaderResourceView> controlView;
		std::array<uint32_t, 4> controlValues{};
		Util::AsyncShaderSet shaders;
		std::shared_ptr<Resources> resources;
		std::atomic<uint32_t> reconstructed{}, fallback{};
		bool failed = false;
	};
}
