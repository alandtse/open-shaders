#pragma once

#include "Globals.h"
#include "RE/B/BSGeometry.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/N/NiAlphaProperty.h"
#include "RE/N/NiNode.h"
#include "RE/N/NiRTTI.h"

#include <array>
#include <cstdint>
#include <string_view>

namespace DX12Native
{
	enum class GeometryRejection : uint8_t { None, Hidden, NonLighting, VisualEffect, Billboard, Blended, UnbakedAlpha, NonSolid, Count };
	struct GeometryParticipation
	{
		bool receiver = false, caster = false;
		GeometryRejection rejection = GeometryRejection::None;
		explicit operator bool() const { return receiver || caster; }
	};

	// Mesh names are never admission criteria; camera-facing node types and authored material flags are.
	inline bool HasBillboardAncestor(const RE::NiAVObject* parent, uint32_t frame)
	{
		struct Entry { const RE::NiAVObject* parent = nullptr; uint32_t frame = UINT32_MAX; bool result = false; };
		static thread_local std::array<Entry, 1024> cache{};
		if (!parent)
			return false;
		auto& entry = cache[(reinterpret_cast<uintptr_t>(parent) >> 4) % cache.size()];
		if (frame != UINT32_MAX && entry.parent == parent && entry.frame == frame)
			return entry.result;
		bool result = false;
		for (auto* node = parent; node; node = node->parent) {
			const auto* rtti = node->GetRTTI();
			if (rtti && rtti->GetName() && std::string_view(rtti->GetName()) == "NiBillboardNode") {
				result = true;
				break;
			}
		}
		if (frame != UINT32_MAX)
			entry = { parent, frame, result };
		return result;
	}

	inline GeometryParticipation ClassifyGeometryWithRuntime(RE::BSGeometry& geometry, const auto& runtime,
		bool allowAlphaBake, bool actor, uint32_t frame, bool verifiedLightingProperty = false)
	{
		if (geometry.GetAppCulled())
			return { false, false, GeometryRejection::Hidden };
		const auto* property = runtime.shaderProperty.get();
		if (!property || (!verifiedLightingProperty && property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get()))
			return { false, false, GeometryRejection::NonLighting };
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (property->flags.any(Flag::kRefraction, Flag::kTempRefraction, Flag::kDecal, Flag::kDynamicDecal,
				Flag::kSoftEffect, Flag::kScreendoorAlphaFade))
			return { false, false, GeometryRejection::VisualEffect };
		if (property->flags.any(Flag::kBillboard))
			return { false, false, GeometryRejection::Billboard };
		const bool alphaTest = runtime.alphaProperty && runtime.alphaProperty->GetAlphaTesting();
		const bool alphaBlend = runtime.alphaProperty && runtime.alphaProperty->GetAlphaBlending();
		if (alphaBlend && (!alphaTest || actor || runtime.alphaProperty->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kOne))
			return { false, false, GeometryRejection::Blended };
		if (alphaTest && !allowAlphaBake && !(actor && runtime.skinInstance && !alphaBlend))
			return { false, false, GeometryRejection::UnbakedAlpha };
		if (HasBillboardAncestor(geometry.parent, frame))
			return { false, false, GeometryRejection::Billboard };
		const bool depthWriting = property->flags.any(Flag::kZBufferWrite);
		const bool caster = property->flags.any(Flag::kCastShadows) || (actor && runtime.skinInstance) || (allowAlphaBake && depthWriting);
		if (!depthWriting && !caster)
			return { false, false, GeometryRejection::NonSolid };
		return { depthWriting, caster, GeometryRejection::None };
	}

	inline GeometryParticipation ClassifyGeometry(RE::BSGeometry& geometry, bool allowAlphaBake, bool actor = false, uint32_t frame = UINT32_MAX)
	{
		return ClassifyGeometryWithRuntime(geometry, geometry.GetGeometryRuntimeData(), allowAlphaBake, actor, frame);
	}
}
