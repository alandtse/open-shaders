#pragma once

#include "RE/A/Actor.h"
#include "RE/B/BSGeometry.h"
#include "RE/B/BSVisit.h"
#include "RE/B/BSXFlags.h"
#include "RE/N/NiSwitchNode.h"
#include "RE/P/Projectile.h"
#include "RE/T/TESObjectREFR.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <unordered_map>

namespace ScreenSpacePhysicalParticles::Utils
{
	struct GeometryOwnership
	{
		bool hasReference{};
		bool explicitStatic{};
		bool door{};
		bool invalidReference{};
		bool dynamicReference{};
		bool dynamicSceneFlags{};
	};

	/**
	 * @brief True when a_geometry can be drawn into a position-only capture.
	 * @param a_includeMovable Also accept doors, containers and clutter; only for captures that refresh often enough to follow them.
	 */
	[[nodiscard]] bool IsPositionOnlyCaptureGeometry(RE::BSGeometry* a_geometry, bool a_includeMovable = false) noexcept;

	/** @brief True when the engine keeps a_node's world bound around everything below it, so it can stand in for its contents. */
	[[nodiscard]] inline bool HasEnclosingBound(const RE::NiNode& a_node) noexcept
	{
		using Flag = RE::NiAVObject::Flag;
		const auto& bound = a_node.worldBound;
		return bound.radius > 0.0F && std::isfinite(bound.radius) && Util::IsFinite(bound.center) &&
		       a_node.GetFlags().none(Flag::kAlwaysDraw, Flag::kFixedBound);
	}

	/** @brief Default branch test for TraverseCaptureGeometries: walks everything. */
	struct WalkAllBranches
	{
		bool operator()(const RE::NiBound&) const noexcept { return false; }
	};

	/**
	 * @brief Walks a_geometry's active switch branch and calls a_callback for each geometry until it stops.
	 * @param a_rejects Returns true for a world bound whose contents a_callback would all ignore, which skips that branch.
	 */
	template <class Callback, class Rejects = WalkAllBranches>
	RE::BSVisit::BSVisitControl TraverseCaptureGeometries(RE::NiAVObject* a_object, Callback& a_callback, const Rejects& a_rejects = {})
	{
		using Control = RE::BSVisit::BSVisitControl;
		if (!a_object || a_object->GetAppCulled())
			return Control::kContinue;
		if (auto* geometry = a_object->AsGeometry())
			return a_callback(geometry);
		auto* node = a_object->AsNode();
		if (!node || (HasEnclosingBound(*node) && a_rejects(node->worldBound)))
			return Control::kContinue;
		const auto& children = node->GetChildren();
		if (auto* switchNode = a_object->AsSwitchNode()) {
			const auto activeIndex = switchNode->GetSwitchRuntimeData().index;
			if (activeIndex < 0 || static_cast<std::size_t>(activeIndex) >= children.free_idx())
				return Control::kContinue;
			return TraverseCaptureGeometries(children[static_cast<std::uint16_t>(activeIndex)].get(), a_callback, a_rejects);
		}
		for (std::uint16_t index = 0; index < children.free_idx(); ++index) {
			if (TraverseCaptureGeometries(children[index].get(), a_callback, a_rejects) == Control::kStop)
				return Control::kStop;
		}
		return Control::kContinue;
	}

	/** @brief Classifies a_object's owning reference and, when asked, its BSX scene flags. */
	[[nodiscard]] inline GeometryOwnership ClassifyGeometryOwnership(
		RE::NiAVObject* a_object, bool a_checkSceneFlags) noexcept
	{
		GeometryOwnership result{};
		if (auto* owner = a_object ? a_object->GetUserData() : nullptr) {
			result.hasReference = true;
			if (owner->As<RE::Actor>() || owner->As<RE::Projectile>()) {
				result.dynamicReference = true;
			} else if (owner->IsDeleted() || owner->IsDisabled()) {
				result.invalidReference = true;
			} else if (const auto* base = owner->GetBaseObject()) {
				result.explicitStatic =
					base->Is(RE::FormType::Static, RE::FormType::StaticCollection);
				result.door = base->Is(RE::FormType::Door);
			}
			return result;
		}
		if (!a_checkSceneFlags)
			return result;

		static const RE::BSFixedString bsxName("BSX");
		constexpr auto rejectedBSX = Util::kDynamicGeometryBSXFlags |
		                             static_cast<std::int32_t>(RE::BSXFlags::Flag::kEditorMarker);
		for (auto* object = a_object; object; object = object->parent) {
			if (auto* fadeNode = object->AsFadeNode()) {
				if (auto* extraData = fadeNode->GetExtraData(bsxName)) {
					const auto value = static_cast<const RE::BSXFlags*>(extraData)->value;
					if ((static_cast<std::int32_t>(value) & rejectedBSX) != 0) {
						result.dynamicSceneFlags = true;
						break;
					}
				}
			}
		}
		return result;
	}

	namespace detail
	{
		[[nodiscard]] inline bool IsUnsupportedGeometryType(RE::BSGeometry* a_geometry) noexcept
		{
			if (!a_geometry)
				return true;
			using Type = RE::BSGeometry::Type;
			const auto type = a_geometry->GetType().get();
			return type == Type::kParticles || type == Type::kStripParticles ||
			       type == Type::kDynamicTriShape || type == Type::kMultiStreamInstanceTriShape ||
			       type == Type::kParticleShaderDynamicTriShape || type == Type::kLines ||
			       type == Type::kDynamicLines || type == Type::kInstanceGroup;
		}
	}

	/** @brief True for a static, unskinned geometry whose shape a position-only capture can represent. */
	[[nodiscard]] inline bool IsSolidCaptureCandidate(
		RE::BSGeometry* a_geometry,
		const RE::BSShaderProperty* a_shaderProperty) noexcept
	{
		if (!a_geometry)
			return false;
		if (!a_shaderProperty)
			return false;

		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		const auto& flags = a_shaderProperty->flags;
		if (flags.any(
				Flag::kSkinned,
				Flag::kCharacterLighting,
				Flag::kFace,
				Flag::kFaceGenRGBTint,
				Flag::kWeaponBlood,
				Flag::kTreeAnim,
				Flag::kBillboard))
			return false;

		const auto& geometryData = a_geometry->GetGeometryRuntimeData();
		if (geometryData.skinInstance)
			return false;
		if (geometryData.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED))
			return false;
		if (detail::IsUnsupportedGeometryType(a_geometry))
			return false;

		return true;
	}

	/** @brief True when the geometry is scene geometry rather than an actor, projectile or invalid attachment. */
	[[nodiscard]] inline bool IsSolidSceneGeometry(
		const RE::BSShaderProperty* a_shaderProperty,
		const GeometryOwnership& a_ownership,
		bool a_includeMovable) noexcept
	{
		if (a_ownership.dynamicReference || a_ownership.invalidReference)
			return false;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (a_shaderProperty->flags.all(Flag::kMultiTextureLandscape) ||
			a_ownership.explicitStatic || (a_includeMovable && a_ownership.hasReference))
			return true;
		return !a_ownership.hasReference && !a_ownership.dynamicSceneFlags;
	}

	/** @brief Position-only input layouts for captured scene geometry, cached per vertex descriptor. */
	class CaptureInputLayouts
	{
	public:
		/** @param a_name RenderDoc name given to every layout this cache creates. */
		explicit CaptureInputLayouts(const char* a_name) noexcept :
			name(a_name) {}

		/**
		 * @brief The layout binding @p a_desc's position stream to @p a_vertexShader, or null when the descriptor is unsupported.
		 * @note Failures are cached too, so an unsupported descriptor costs one lookup per draw.
		 */
		[[nodiscard]] ID3D11InputLayout* Get(const RE::BSGraphics::VertexDesc& a_desc, ID3DBlob* a_vertexShader);

		/** @brief Releases every cached layout; call when the capture vertex shader is recompiled. */
		void Clear() noexcept { layouts.clear(); }

	private:
		const char* name;
		std::unordered_map<std::uint64_t, winrt::com_ptr<ID3D11InputLayout>> layouts;
	};

	/** @brief Everything the input assembler needs to draw one captured geometry. */
	struct CaptureDraw
	{
		ID3D11InputLayout* layout{};
		ID3D11Buffer* vertexBuffer{};
		ID3D11Buffer* indexBuffer{};
		UINT stride{};
		std::uint32_t indexCount{};
	};

	/** @brief Resolves @p a_geometry's buffers and layout, or nothing when it is not a drawable tri-shape. */
	[[nodiscard]] std::optional<CaptureDraw> PrepareCaptureDraw(
		RE::BSGeometry* a_geometry, CaptureInputLayouts& a_layouts, ID3DBlob* a_vertexShader);

	/** @brief The 3x4 object-to-world rows of @p a_world, scale folded in and translated by -@p a_origin. */
	[[nodiscard]] std::array<float4, 3> CaptureWorldRows(const RE::NiTransform& a_world, const RE::NiPoint3& a_origin = {}) noexcept;

	/** @brief Binds @p a_draw to the input assembler and issues its indexed draw. */
	void IssueCaptureDraw(ID3D11DeviceContext* a_context, const CaptureDraw& a_draw);
}
