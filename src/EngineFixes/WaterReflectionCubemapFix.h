#pragma once

#include "EngineFix.h"

struct WaterReflectionCubemapFix : EngineFix
{
	std::string GetName() override { return "Water Reflection Cubemap Fix"; }

	void Install() override;

	/** @brief Whether a cube map camera belongs to this fix's exterior reflection. */
	static bool IsExteriorReflectionCamera(const RE::NiAVObject* camera);
	/** @brief Whether the exterior fallback has drawn into the cubemap since its last clear. */
	static bool HasExteriorCapture() { return captureCell != nullptr; }
	/** @brief Frame count excluding scheduled pauses between exterior captures. */
	static uint GetCaptureFrame();
	/** @brief Records a drawn cubemap face so the exterior fallback can skip this frame. */
	static void OnCubemapRendered();
	/** @brief Return true when a water camera starts a capture at a distant origin. */
	static bool UpdateCaptureOrigin(const RE::NiAVObject* camera);

private:
	static void ResetCubemapOnSceneChange();
	/** @brief Renders the reflection cubemap on sky-lit exterior frames where no water reflection rendered it. */
	static void RenderExteriorCubemap();

	/** @brief CS's own dynamic reflection, built like an exterior water's; it lives for the session. */
	static inline RE::TESWaterReflections* exteriorReflections = nullptr;
	static inline const RE::TESObjectCELL* captureCell = nullptr;
	/** @brief Frame in which a reflection cubemap face last rendered. */
	static inline uint lastCubemapFrame = UINT32_MAX;

	struct Main_RenderWaterEffects
	{
		static void thunk();
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSWaterShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
