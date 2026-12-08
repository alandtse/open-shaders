#pragma once

namespace ClusteredLighting
{
	/** @brief Engine geometry callbacks installed by the selected light renderer at boot. */
	struct GeometryCallbacks
	{
		bool (*enabled)() = nullptr;
		void (*before)(RE::BSRenderPass*) = nullptr;
		void (*populate)(RE::BSRenderPass*) = nullptr;
		void (*after)(RE::BSRenderPass*) = nullptr;
		bool bindContactDepth = false;
		bool lightingOnly = false;
	};

	// Register one complete boot-time owner before any geometry hook can execute.
	void InstallGeometryHooks(const GeometryCallbacks& owner);
	/** @brief Populate geometry-specific lights when a replacement owner is active. */
	bool PopulateGeometryLights(RE::BSRenderPass* pass);
	/** @brief Clear per-frame render-pass pointer validation. */
	void ResetGeometryValidation();
	/** @brief Raise the engine limit for attachments that emit magic lights. */
	void UnlockMagicLightLimit();
	/** @brief Find the closest room or portal node in a renderable's ancestry. */
	RE::NiNode* GetParentRoomNode(RE::NiAVObject* object);
}
