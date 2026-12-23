#pragma once

#include "ClusteredLightData.h"
#include "LightingOwnership.h"

namespace ClusteredLighting
{
	/** @brief Engine geometry callbacks installed by the selected light renderer at boot. */
	struct GeometryCallbacks
	{
		LightingOwnership::GeometryActivation activation;
		void (*before)(RE::BSRenderPass*) = nullptr;
		void (*populate)(RE::BSRenderPass*) = nullptr;
		void (*after)(RE::BSRenderPass*) = nullptr;
		bool bindContactDepth = false;
	};

	/** @brief Install geometry hooks and register their active light owner. */
	void InstallGeometryHooks(const GeometryCallbacks& owner);
	/** @brief Populate geometry-specific lights when a replacement owner is active. */
	bool PopulateGeometryLights(RE::BSRenderPass* pass);
	/** @brief Clear per-frame render-pass pointer validation. */
	void ResetGeometryValidation();
	/** @brief Raise the engine limit for attachments that emit magic lights. */
	void UnlockMagicLightLimit();
	/** @brief Find the closest room or portal node in a renderable's ancestry. */
	RE::NiNode* GetParentRoomNode(RE::NiAVObject* object);
	bool IsWorldGeometry();
	template <class Light>
	inline void ClearStrictLightData(StrictLightBuffer<Light>& data, bool resetGeometry) noexcept
	{
		data.NumStrictLights = 0;
		data.ShadowBitMask = 0;
		if (resetGeometry) {
			data.RoomIndex = -1;
			data.FirstPerson = 0;
			data.WorldEyePosition = float4{};
		}
	}

	template <class Rooms>
	int ResolveRoomIndex(RE::NiAVObject* geometry, const Rooms& rooms)
	{
		if (!rooms.empty())
			if (auto* room = GetParentRoomNode(geometry))
				if (const auto it = rooms.find(room); it != rooms.end())
					return it->second;
		return -1;
	}
}
