#pragma once

#include "Globals.h"
#include "IlluminationCoverage.h"
#include "IlluminationTerrain.h"
#include "RE/B/BSGeometry.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/N/NiAlphaProperty.h"
#include "RE/N/NiNode.h"
#include "RE/N/NiRTTI.h"
#include "RE/T/TESBoundObject.h"
#include "Utils/Game.h"

#include <array>
#include <cstdint>
#include <string_view>

namespace DX12Native
{
	/** @brief Entries in the per-thread lighting-material participation cache. */
	inline constexpr size_t kMaterialCacheSize = 2048;

	/** @brief Placed objects whose world transforms can change without creating a dynamic form. */
	[[nodiscard]] inline bool IsPlacedMover(const RE::TESBoundObject* base)
	{
		return base && (base->Is(RE::FormType::Door, RE::FormType::MovableStatic, RE::FormType::Container,
							RE::FormType::Activator, RE::FormType::TalkingActivator) ||
						   (base->IsInventoryObject() && !base->Is(RE::FormType::Light)));
	}

	/** @brief Rigid triangle formats supported by the scene preparation decoder. */
	inline bool IsSupportedRigidGeometryType(RE::BSGeometry::Type a_type) noexcept
	{
		switch (a_type) {
		case RE::BSGeometry::Type::kTriShape:
		case RE::BSGeometry::Type::kMeshLODTriShape:
		case RE::BSGeometry::Type::kLODMultiIndexTriShape:
		case RE::BSGeometry::Type::kMultiIndexTriShape:
		case RE::BSGeometry::Type::kSubIndexTriShape:
		case RE::BSGeometry::Type::kSubIndexLandTriShape:
			return true;
		default:
			return false;
		}
	}

	/** @brief Reports whether a billboard node is among the ancestors of a node. */
	inline bool HasBillboardAncestor(const RE::NiAVObject* parent, uint32_t frame)
	{
		struct Entry
		{
			const RE::NiAVObject* parent = nullptr;
			uint32_t frame = UINT32_MAX;
			bool result = false;
		};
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

	/** @brief Accepts lighting subclasses on live geometry, never calling through a queued shadow property. */
	inline bool IsLightingProperty(const RE::BSShaderProperty* property, bool renderPass = false)
	{
		if (!property)
			return false;
		static const auto lightingVtable = RE::VTABLE_BSLightingShaderProperty[0].address();
		if (*reinterpret_cast<const std::uintptr_t*>(property) == lightingVtable)
			return true;
		if (renderPass && Util::IsShadowMapPass())
			return false;
		const auto* rtti = property->GetRTTI();
		return rtti && rtti->IsKindOf(globals::rtti::BSLightingShaderPropertyRTTI.get());
	}

	/** @brief Classifies geometry participation from runtime shader and alpha state. */
	inline GeometryParticipation ClassifyGeometryWithRuntime(RE::BSGeometry& geometry, const auto& runtime,
		bool allowAlphaBake, bool actor, uint32_t frame, bool verifiedLightingProperty = false)
	{
		if (geometry.GetAppCulled())
			return { false, false, GeometryRejection::Hidden };
		const auto* property = runtime.shaderProperty.get();
		if (!property || (!verifiedLightingProperty && !IsLightingProperty(property)))
			return { false, false, GeometryRejection::NonLighting };
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if constexpr (requires { static_cast<uint64_t>(property->flags.underlying()); }) {
			if (verifiedLightingProperty && frame != UINT32_MAX && !allowAlphaBake && !actor && !runtime.alphaProperty) {
				struct Entry
				{
					uintptr_t property = 0;
					uint64_t flags = 0;
					GeometryParticipation participation;
				};
				static thread_local std::array<Entry, kMaterialCacheSize> materials{};
				const auto identity = reinterpret_cast<uintptr_t>(property);
				const auto flags = static_cast<uint64_t>(property->flags.underlying());
				auto& cached = materials[(identity >> 4) % materials.size()];
				if (cached.property != identity || cached.flags != flags) {
					GeometryParticipation result;
					if (property->flags.any(Flag::kRefraction, Flag::kTempRefraction, Flag::kDecal, Flag::kDynamicDecal,
							Flag::kSoftEffect, Flag::kScreendoorAlphaFade))
						result.rejection = GeometryRejection::VisualEffect;
					else if (property->flags.any(Flag::kBillboard))
						result.rejection = GeometryRejection::Billboard;
					else {
						result.receiver = property->flags.any(Flag::kZBufferWrite);
						result.caster = property->flags.any(Flag::kCastShadows);
						if (!result)
							result.rejection = GeometryRejection::NonSolid;
					}
					cached = { identity, flags, result };
				}
				if ((cached.participation.rejection == GeometryRejection::None || cached.participation.rejection == GeometryRejection::NonSolid) &&
					HasBillboardAncestor(geometry.parent, frame))
					return { false, false, GeometryRejection::Billboard };
				return cached.participation;
			}
		}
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

	/** @brief Recognizes a blended surface that filters light instead of adding its own. */
	inline bool FiltersLight(const RE::BSShaderProperty& property, const RE::NiAlphaProperty* alpha)
	{
		constexpr float kMaxGlow = 0.1f;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (!alpha || !alpha->GetAlphaBlending() || alpha->GetAlphaTesting() || alpha->GetControllers() || property.GetControllers() ||
			alpha->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kOne || !property.flags.any(Flag::kCastShadows))
			return false;
		if (!property.flags.any(Flag::kOwnEmit))
			return true;
		const auto& shader = static_cast<const RE::BSLightingShaderProperty&>(property);
		const auto* color = shader.emissiveColor;
		return !color || std::max({ color->red, color->green, color->blue }) * shader.emissiveMult <= kMaxGlow;
	}

	/** @brief Admit additional rigid lighting surfaces after checking the original shadow policy. */
	inline GeometryParticipation ExtendIlluminationCoverage(RE::BSGeometry& geometry, GeometryParticipation roles, uint32_t frame,
		bool admitGlass = false)
	{
		if (roles || (roles.rejection != GeometryRejection::NonSolid && roles.rejection != GeometryRejection::Blended &&
						 roles.rejection != GeometryRejection::UnbakedAlpha))
			return roles;
		const auto& runtime = geometry.GetGeometryRuntimeData();
		const auto* property = runtime.shaderProperty.get();
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (!property || property->flags.any(Flag::kCloudLOD, Flag::kMenuScreen) || HasBillboardAncestor(geometry.parent, frame))
			return roles;
		// Blend-only sheets and visual effects keep their original rejection.
		const bool cutout = runtime.alphaProperty && runtime.alphaProperty->GetAlphaTesting() &&
		                    !runtime.alphaProperty->GetControllers() && !property->GetControllers();
		return WithIlluminationCoverage(roles, DX12::IlluminationTerrain::IsTerrain(property), cutout,
			admitGlass && FiltersLight(*property, runtime.alphaProperty.get()));
	}

	/** @brief Streamed LOD needs active index ranges from the world scan. */
	inline bool IsIlluminationLod(const RE::BSGeometry& geometry)
	{
		using Type = RE::BSGeometry::Type;
		const auto type = geometry.GetType().get();
		if (type != Type::kMeshLODTriShape && type != Type::kSubIndexTriShape &&
			type != Type::kSubIndexLandTriShape && type != Type::kLODMultiIndexTriShape)
			return false;
		const auto& land = RE::BGSTerrainManager::GetLODLandRoot();
		const auto& objects = RE::BGSTerrainManager::GetLODObjectRoot();
		for (const RE::NiAVObject* node = geometry.parent; node; node = node->parent) {
			if (node == land.get() || node == objects.get())
				return true;
		}
		return false;
	}

	/** @brief Classifies geometry participation from the geometry's own runtime data. */
	inline GeometryParticipation ClassifyGeometry(RE::BSGeometry& geometry, bool allowAlphaBake, bool actor = false, uint32_t frame = UINT32_MAX)
	{
		return ClassifyGeometryWithRuntime(geometry, geometry.GetGeometryRuntimeData(), allowAlphaBake, actor, frame);
	}
}
