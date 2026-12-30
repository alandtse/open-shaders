#pragma once

#include "DirectLighting.h"
#include "Utils/AsyncShaderSet.h"

#include <atomic>
#include <d3d11_4.h>
#include <memory>

struct GraphicsBackend;
namespace DX12
{
	struct IlluminationSettings;
}

namespace DX12Native
{
	struct TopLevel;
	struct CharacterCasterFrame;
	struct CutoutSet;

	/** @brief World G-buffer and its active render extent at the deferred handoff. */
	struct IlluminationInputs
	{
		ID3D11ShaderResourceView* main;
		ID3D11ShaderResourceView* normalGloss;
		ID3D11ShaderResourceView* reflectance;
		ID3D11ShaderResourceView* depth;
		ID3D11ShaderResourceView* albedo;
		ID3D11ShaderResourceView* motion;
		ID3D11ShaderResourceView* receiverDepth = nullptr;
		UINT width = 0, height = 0;
		std::shared_ptr<const CutoutSet> cutouts;
		LampClearances clearances;
	};

	/** @brief Reconstructed lighting for the deferred and water composites. */
	struct IlluminationOutputs
	{
		ID3D11ShaderResourceView* diffuse = nullptr;
		ID3D11ShaderResourceView* specular = nullptr;
		ID3D11ShaderResourceView* receivers = nullptr;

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
		/** @brief Release the cache and retire in-flight work after a scene or shader reset. */
		void Reset();
		/** @brief Release finished submissions before the shadow caster pool picks its next slot. */
		void RetireCompleted();
		/** @brief Queue the opaque receiver snapshot and the DXR pass. */
		bool Submit(const GraphicsBackend&, const IlluminationInputs&, const DX12::IlluminationSettings&,
			std::shared_ptr<const TopLevel>, std::shared_ptr<const CharacterCasterFrame>);
		/** @brief Order the deferred composite after the GPU writes without waiting on the CPU. */
		IlluminationOutputs Acquire();
		/** @brief Signals reconstructed by the main filter on the last submission. */
		uint32_t ReconstructionMask() const { return reconstructed.load(std::memory_order_relaxed); }
		/** @brief Requested signals that needed the compact filter or a spatial resolve. */
		uint32_t FallbackMask() const { return fallback.load(std::memory_order_relaxed); }

	private:
		struct Resources;
		winrt::com_ptr<ID3D11ComputeShader> prepare;
		Util::AsyncShaderSet shaders;
		std::shared_ptr<Resources> resources;
		std::atomic<uint32_t> reconstructed{}, fallback{};
		bool failed = false;
	};
}
