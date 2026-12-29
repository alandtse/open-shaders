#pragma once

#include "DirectLightingPolicy.h"

#include <d3d11_4.h>
#include <memory>

struct GraphicsBackend;

namespace DX12Native
{
	struct ShadowMaskFrame;

	/** @brief Traces lamp and sun visibility for the raster renderer in place of shadow maps. */
	class DirectLightingPass
	{
	public:
		~DirectLightingPass();
		/** @brief Drops history and retires in-flight work after a scene, setting or shader change. */
		void Reset();
		/** @brief Releases the shadow frames of finished traces so the next shadow trace can reuse them. */
		void RetireCompleted();
		/** @brief Traces visibility for the receiver of one shadow frame and orders later D3D11 work after it. */
		bool Submit(const GraphicsBackend& backend, const std::shared_ptr<const ShadowMaskFrame>& receiver);
		/** @brief Binds the visibility for pixel and compute shaders, or unbinds it while shadow maps are in use. */
		void Bind(uint32_t frame);
		/** @brief Binds the world visibility volume for a compute consumer. */
		void BindCompute(ID3D11DeviceContext* context, uint32_t frame) const;
		/** @brief Binds the world visibility volume for a pixel consumer with isolated state. */
		void BindPixel(ID3D11DeviceContext* context, uint32_t frame) const;
		/** @brief Shadow-map replacement state, readable from worker threads. */
		ShadowMapReplacement& Replacement() { return replacement; }
		const ShadowMapReplacement& Replacement() const { return replacement; }
		/** @brief Reports a failure that keeps shadow maps in use until the next reset. */
		bool Failed() const { return failed; }

	private:
		struct Resources;
		ID3D11ShaderResourceView* VolumeView(uint32_t frame) const;
		std::shared_ptr<Resources> resources;
		ShadowMapReplacement replacement;
		uint32_t tracedFrame = UINT32_MAX;
		bool failed = false;
	};
}
