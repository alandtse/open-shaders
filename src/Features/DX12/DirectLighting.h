#pragma once

#include "DirectLightingPolicy.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <memory>
#include <winrt/base.h>

struct GraphicsBackend;

namespace DX12Native
{
	struct ShadowMaskFrame;
	struct IlluminationBins;

	/** @brief Lamps of one light inventory with the clearance their surroundings need. */
	struct LampClearances
	{
		std::shared_ptr<const void> inventory;
		winrt::com_ptr<ID3D12Resource> lamps;
		uint32_t count = 0;
		std::shared_ptr<const IlluminationBins> coarse;
	};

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
		bool Submit(const GraphicsBackend& backend, const std::shared_ptr<const ShadowMaskFrame>& receiver,
			const DX12::DirectLightingSettings& settings, bool canOwnDirect);
		/** @brief Discard an unusable screen and suppress further reuse of its volume. */
		void CancelDelivery();
		/** @brief Delivers full lamp and sun visibility without tracing or allocating shadow grids. */
		void SubmitUnshadowed(uint32_t frame);
		/** @brief Returns to shadow maps until a traced frame is ready. */
		void EndUnshadowed();
		/** @brief Binds the visibility for pixel and compute shaders, or unbinds it while shadow maps are in use. */
		void Bind(uint32_t frame);
		/** @brief Binds the volume and, for matching opaque receivers, this frame's visibility image. */
		void BindCompute(ID3D11DeviceContext* context, uint32_t frame, bool receivers = false) const;
		/** @brief Binds the world visibility volume for a pixel consumer with isolated state. */
		void BindPixel(ID3D11DeviceContext* context, uint32_t frame) const;
		/** @brief Returns the lamps measured in a frame. Later work on the same queue may read them until the next trace. */
		LampClearances Clearances(uint32_t frame) const;
		/** @brief Shadow-map replacement state, readable from worker threads. */
		ShadowMapReplacement& Replacement() { return replacement; }
		const ShadowMapReplacement& Replacement() const { return replacement; }
		/** @brief Reports a failure that keeps shadow maps in use until the next reset. */
		bool Failed() const { return failed || unshadowedFailed; }

	private:
		struct Resources;
		ID3D11ShaderResourceView* VolumeView(uint32_t frame) const;
		std::shared_ptr<Resources> resources;
		ShadowMapReplacement replacement;
		winrt::com_ptr<ID3D11ShaderResourceView> unshadowed;
		float unshadowedFill = 0.f;
		bool unshadowedFailed = false;
		uint32_t tracedFrame = UINT32_MAX;
		bool failed = false;
	};
}
