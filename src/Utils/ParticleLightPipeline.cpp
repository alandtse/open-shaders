#include "ParticleLightPipeline.h"
#include "LightingOwnership.h"
#include "Utils/TracyZones.h"

#include "Feature.h"
#include "Features/DX12/FullShadowLightConsolidation.h"
#include "Features/LightLimitFix/RadiusMath.h"

#include "Globals.h"
#include "ShaderCache.h"
#include "Util.h"
#include "Utils/MathUtils.h"
#include "Utils/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <unordered_map>
#include <utility>

namespace
{
	constexpr float kFullDiffuseTriangleArea = 12000.0f;

	float BillboardDiffuseWeight(RE::BSTriShape& a_shape, RE::BSGraphics::TriShape& a_mesh)
	{
		using Vertex = RE::BSGraphics::Vertex;
		const auto& shape = a_shape.GetTrishapeRuntimeData();
		if (!shape.triangleCount || !shape.vertexCount)
			return 0.0f;

		const auto& desc = a_mesh.vertexDesc;
		const auto stride = static_cast<uint32_t>(std::bit_cast<uint64_t>(desc) & 0xF) * sizeof(float);
		const bool full = desc.HasFlag(Vertex::VF_FULLPREC) ||
		                  (desc.HasFlag(Vertex::VF_UV) && desc.GetAttributeOffset(Vertex::VA_TEXCOORD0) >= 16);
		if (!a_mesh.rawVertexData || !a_mesh.rawIndexData || !desc.HasFlag(Vertex::VF_VERTEX) ||
			stride < 3 * (full ? sizeof(float) : sizeof(uint16_t))) {
			const float radius = a_shape.GetModelData().modelBound.radius;
			// GPU-only billboards use their projected disk area per triangle.
			return std::clamp(std::numbers::pi_v<float> * radius * radius / (shape.triangleCount * kFullDiffuseTriangleArea), 0.0f, 1.0f);
		}

		auto position = [&](uint16_t index) {
			const auto* data = a_mesh.rawVertexData + index * stride;
			if (full) {
				RE::NiPoint3 p;
				std::memcpy(&p, data, sizeof(p));
				return p;
			}
			uint16_t half[3];
			std::memcpy(half, data, sizeof(half));
			using DirectX::PackedVector::XMConvertHalfToFloat;
			return RE::NiPoint3{ XMConvertHalfToFloat(half[0]), XMConvertHalfToFloat(half[1]), XMConvertHalfToFloat(half[2]) };
		};

		double areaSum = 0.0;
		double weightedSum = 0.0;
		for (uint32_t i = 0; i < shape.triangleCount; ++i) {
			const auto* indices = a_mesh.rawIndexData + 3 * i;
			if (std::max({ indices[0], indices[1], indices[2] }) >= shape.vertexCount)
				continue;
			const auto a = position(indices[0]);
			const float area = 0.5f * (position(indices[1]) - a).Cross(position(indices[2]) - a).Length();
			if (std::isfinite(area)) {
				areaSum += area;
				weightedSum += area * std::min(area / kFullDiffuseTriangleArea, 1.0f);
			}
		}
		return areaSum > 0.0 ? static_cast<float>(weightedSum / areaSum) : 0.0f;
	}

	bool IsNearWhiteTint(const RE::NiColorA& a_color)
	{
		const float avg = (a_color.red + a_color.green + a_color.blue) / 3.0f;
		return std::abs(a_color.red - avg) < 0.02f &&
		       std::abs(a_color.green - avg) < 0.02f &&
		       std::abs(a_color.blue - avg) < 0.02f &&
		       avg > 0.92f;
	}

	struct EmissiveTintCandidate
	{
		bool valid = false;
		float distanceSq = std::numeric_limits<float>::max();
		float luma = -1.0f;
		RE::NiColorA tint{};
	};

	void UpdateEmissiveTintCandidate(EmissiveTintCandidate& a_candidate, float a_distanceSq, float a_luma, const RE::NiColorA& a_tint)
	{
		const bool isCloser = a_distanceSq + 1e-3f < a_candidate.distanceSq;
		const bool sameDistance = std::abs(a_distanceSq - a_candidate.distanceSq) <= 1e-3f;
		if (!a_candidate.valid || isCloser || (sameDistance && a_luma > a_candidate.luma)) {
			a_candidate.valid = true;
			a_candidate.distanceSq = a_distanceSq;
			a_candidate.luma = a_luma;
			a_candidate.tint = a_tint;
		}
	}

	RE::NiColorA BuildBillboardFallbackTint(
		const ParticleLights::Config& a_config,
		bool a_hasGradientConfig,
		const ParticleLights::GradientConfig& a_gradientConfig)
	{
		RE::NiColorA fallback{ 1.0f, 1.0f, 1.0f, 1.0f };
		if (a_hasGradientConfig) {
			fallback.red = a_gradientConfig.color.red;
			fallback.green = a_gradientConfig.color.green;
			fallback.blue = a_gradientConfig.color.blue;
		} else {
			fallback.red = a_config.colorMult.red;
			fallback.green = a_config.colorMult.green;
			fallback.blue = a_config.colorMult.blue;
		}
		return fallback;
	}

	RE::BSLightingShaderProperty* GetLightingShaderProperty(RE::NiProperty* a_property)
	{
		if (!a_property || a_property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
			return nullptr;
		return static_cast<RE::BSLightingShaderProperty*>(a_property);
	}

	void ConsiderLightingEmissiveTint(
		RE::BSGeometry* a_geometry,
		RE::BSGeometry* a_ignoreGeometry,
		const RE::NiPoint3& a_targetPosition,
		EmissiveTintCandidate& a_bestAnyTint,
		EmissiveTintCandidate& a_bestNonWhiteTint)
	{
		if (!a_geometry || a_geometry == a_ignoreGeometry)
			return;

		auto* lightingProperty = GetLightingShaderProperty(a_geometry->GetGeometryRuntimeData().shaderProperty.get());
		if (!lightingProperty || !lightingProperty->emissiveColor || lightingProperty->emissiveMult <= 1e-4f)
			return;

		RE::NiColorA emissiveTint{
			std::max(lightingProperty->emissiveColor->red, 0.0f) * lightingProperty->emissiveMult,
			std::max(lightingProperty->emissiveColor->green, 0.0f) * lightingProperty->emissiveMult,
			std::max(lightingProperty->emissiveColor->blue, 0.0f) * lightingProperty->emissiveMult,
			1.0f
		};

		const float emissiveLuma =
			std::max(emissiveTint.red, 0.0f) +
			std::max(emissiveTint.green, 0.0f) +
			std::max(emissiveTint.blue, 0.0f);
		if (emissiveLuma <= 1e-4f)
			return;

		const auto& center = a_geometry->worldBound.center;
		const float dx = center.x - a_targetPosition.x;
		const float dy = center.y - a_targetPosition.y;
		const float dz = center.z - a_targetPosition.z;
		const float distanceSq = (dx * dx) + (dy * dy) + (dz * dz);
		UpdateEmissiveTintCandidate(a_bestAnyTint, distanceSq, emissiveLuma, emissiveTint);
		if (!IsNearWhiteTint(emissiveTint))
			UpdateEmissiveTintCandidate(a_bestNonWhiteTint, distanceSq, emissiveLuma, emissiveTint);
	}

	void CollectNearbyLightingTint(
		RE::NiNode* a_root,
		RE::BSGeometry* a_ignoreGeometry,
		std::uint32_t a_depthRemaining,
		const RE::NiPoint3& a_targetPosition,
		EmissiveTintCandidate& a_bestAnyTint,
		EmissiveTintCandidate& a_bestNonWhiteTint)
	{
		if (!a_root)
			return;

		for (const auto& child : a_root->GetChildren()) {
			auto* childObject = child.get();
			if (!childObject)
				continue;

			if (auto* childGeometry = childObject->AsGeometry())
				ConsiderLightingEmissiveTint(childGeometry, a_ignoreGeometry, a_targetPosition, a_bestAnyTint, a_bestNonWhiteTint);

			if (a_depthRemaining > 0) {
				if (auto* childNode = childObject->AsNode())
					CollectNearbyLightingTint(childNode, a_ignoreGeometry, a_depthRemaining - 1, a_targetPosition, a_bestAnyTint, a_bestNonWhiteTint);
			}
		}
	}

	bool TryGetBillboardSiblingEmissiveTint(RE::BSGeometry* a_billboardGeometry, RE::NiColorA& a_outTint)
	{
		if (!a_billboardGeometry)
			return false;

		auto* billboardParentNode = a_billboardGeometry->parent ? a_billboardGeometry->parent->AsNode() : nullptr;
		if (!billboardParentNode)
			return false;

		RE::NiNode* searchRoot = billboardParentNode;
		if (auto* ownerNode = billboardParentNode->parent ? billboardParentNode->parent->AsNode() : nullptr)
			searchRoot = ownerNode;

		const RE::NiPoint3 targetPosition = a_billboardGeometry->world.translate;
		EmissiveTintCandidate bestAnyTint{};
		EmissiveTintCandidate bestNonWhiteTint{};
		CollectNearbyLightingTint(searchRoot, a_billboardGeometry, 2u, targetPosition, bestAnyTint, bestNonWhiteTint);
		if (!bestAnyTint.valid)
			return false;

		// Prefer non-white sibling emissive tint when available; fall back to closest emissive tint otherwise.
		a_outTint = bestNonWhiteTint.valid ? bestNonWhiteTint.tint : bestAnyTint.tint;
		return true;
	}

	RE::NiColorA BuildEffectMaterialEmissiveTint(RE::BSEffectShaderMaterial* a_material, RE::BSEffectShaderProperty* a_shaderProperty)
	{
		RE::NiColorA materialEmissiveTint{
			a_material->baseColor.red * a_material->baseColorScale,
			a_material->baseColor.green * a_material->baseColorScale,
			a_material->baseColor.blue * a_material->baseColorScale,
			1.0f
		};
		// Fold in the runtime external-emittance override (set for kExternalEmittance effects)
		// so the particle light matches the tint vanilla renders. See Utils/ExternalEmittance.cpp.
		if (auto emittance = a_shaderProperty->emittanceColor) {
			materialEmissiveTint.red *= emittance->red;
			materialEmissiveTint.green *= emittance->green;
			materialEmissiveTint.blue *= emittance->blue;
		}
		return materialEmissiveTint;
	}

	float GetEmissiveTintLuma(const RE::NiColorA& a_tint)
	{
		return std::max(a_tint.red, 0.0f) +
		       std::max(a_tint.green, 0.0f) +
		       std::max(a_tint.blue, 0.0f);
	}

	struct VertexColor
	{
		std::uint8_t data[4];
	};

	bool TryGetMaxAlphaVertexColor(const std::uint8_t* a_rawVertexData, std::uint32_t a_vertexSize, std::uint32_t a_colorOffset, std::uint32_t a_vertexCount, VertexColor& a_outVertexColor)
	{
		if (!a_rawVertexData || a_vertexSize < sizeof(VertexColor) || a_vertexCount == 0)
			return false;
		if (a_colorOffset > (a_vertexSize - sizeof(VertexColor)))
			return false;

		std::uint8_t maxAlpha = 0;
		bool found = false;
		VertexColor bestColor{};

#if defined(_MSC_VER)
		__try
#endif
		{
			for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
				const std::size_t byteOffset = static_cast<std::size_t>(a_vertexSize) * static_cast<std::size_t>(v) + static_cast<std::size_t>(a_colorOffset);
				const auto* vertex = reinterpret_cast<const VertexColor*>(a_rawVertexData + byteOffset);
				const std::uint8_t alpha = vertex->data[3];
				if (alpha > maxAlpha) {
					maxAlpha = alpha;
					bestColor = *vertex;
					found = true;
				}
			}
		}
#if defined(_MSC_VER)
		__except (1) {
			return false;
		}
#endif

		if (found)
			a_outVertexColor = bestColor;
		return found;
	}

	float3 Saturation(float3 color, float saturation)
	{
		const float grey = color.Dot(float3(ISLMath::kLuminanceRed, ISLMath::kLuminanceGreen, ISLMath::kLuminanceBlue));
		color.x = std::max(std::lerp(grey, color.x, saturation), 0.0f);
		color.y = std::max(std::lerp(grey, color.y, saturation), 0.0f);
		color.z = std::max(std::lerp(grey, color.z, saturation), 0.0f);
		return color;
	}
}

namespace ParticleLighting
{
	void Sanitize(Settings& settings)
	{
		settings.ParticleLightsSaturation =
			Util::ClampFiniteOrDefault(settings.ParticleLightsSaturation, kParticleLightsSaturationMin, kParticleLightsSaturationMax, 1.0f);
		settings.ParticleBrightness =
			Util::ClampFiniteOrDefault(settings.ParticleBrightness, kParticleBrightnessMin, kParticleBrightnessMax, 1.0f);
		settings.ParticleRadius =
			Util::ClampFiniteOrDefault(settings.ParticleRadius, kParticleRadiusMin, kParticleRadiusMax, 1.0f);
		settings.BillboardBrightness =
			Util::ClampFiniteOrDefault(settings.BillboardBrightness, kBillboardBrightnessMin, kBillboardBrightnessMax, 1.0f);
		settings.BillboardRadius =
			Util::ClampFiniteOrDefault(settings.BillboardRadius, kBillboardRadiusMin, kBillboardRadiusMax, 1.0f);
		settings.ParticleClusterThreshold =
			Util::ClampFiniteOrDefault(settings.ParticleClusterThreshold, kParticleClusterThresholdMin, kParticleClusterThresholdMax, 32.0f);
		settings.MaxParticlesPerEmitter = std::clamp(settings.MaxParticlesPerEmitter, kMaxParticlesPerEmitterMin, kMaxParticlesPerEmitterMax);
		settings.MaxParticleDistance =
			Util::ClampFiniteOrDefault(settings.MaxParticleDistance, kMaxParticleDistanceMin, kMaxParticleDistanceMax, 6000.0f);
	}

	namespace
	{
		std::atomic<Pipeline*> activePipeline{ nullptr };
	}

	void Pipeline::Install(const bool* enabled)
	{
		ownerEnabled = enabled;
		if (!settings.load(std::memory_order_acquire))
			Configure(Settings{});
		particleLights.GetConfigs();
		activePipeline.store(this, std::memory_order_release);
	}

	void Pipeline::Configure(const Settings& controls)
	{
		std::scoped_lock lock(settingsMutex);
		const auto previous = settings.load(std::memory_order_acquire);
		if (!previous || *previous != controls) {
			settings.store(std::make_shared<const Settings>(controls), std::memory_order_release);
			passFlags.store((controls.EnableParticleLights ? kEnabled : 0u) | (controls.EnableParticleLightsCulling ? kCull : 0u) | (controls.EnableParticleLightsDetection ? kDetect : 0u), std::memory_order_release);
		}
	}

	bool Pipeline::DetectionEnabled() const
	{
		return (passFlags.load(std::memory_order_acquire) & kDetect) != 0;
	}

	bool ShouldDrawPass(RE::BSRenderPass* pass)
	{
		const auto pipeline = activePipeline.load(std::memory_order_acquire);
		return !pipeline || pipeline->CheckPass(pass);
	}

	void Pipeline::AdvanceFrame()
	{
		eastl::vector<ParticleLightInfo> retired;
		{
			std::lock_guard<std::mutex> queueLock{ particleLightsQueueMutex };
			retired.swap(currentParticleLights);
			currentParticleLights.swap(queuedParticleLights);
			emitterCount.store(static_cast<uint32_t>(currentParticleLights.size()), std::memory_order_relaxed);
			particleLightsReferences.clear();
		}
	}

	void Pipeline::ClearEmitters()
	{
		eastl::vector<ParticleLightInfo> retiredCurrent, retiredQueued;
		{
			std::lock_guard lock{ particleLightsQueueMutex };
			retiredCurrent.swap(currentParticleLights);
			retiredQueued.swap(queuedParticleLights);
			particleLightsReferences.clear();
			emitterCount.store(0, std::memory_order_relaxed);
		}
	}

	void Pipeline::ClearBaselineLuminance()
	{
		std::lock_guard lock{ cachedParticleLightsMutex };
		cachedParticleLights.clear();
	}

	void Pipeline::AddBaselineLuminance(RE::NiPoint3& targetPosition, int& numHits, float& lightLevel)
	{
		auto shaderCache = globals::shaderCache;
		if (!shaderCache->IsEnabled())
			return;

		std::shared_lock<std::shared_mutex> lk{ cachedParticleLightsMutex };
		int particleLightsDetectionHits = 0;
		if (DetectionEnabled()) {
			for (auto& light : cachedParticleLights) {
				const float luminance = light.grey * ISLMath::ParticleFalloff((light.position - targetPosition).SqrLength(), light.radius);
				lightLevel += luminance;
				if (luminance > 0.0)
					particleLightsDetectionHits++;
			}
		}
		numHits += particleLightsDetectionHits;
	}

	Pipeline::ParticleLightReference Pipeline::GetParticleLightConfigs(RE::BSRenderPass* a_pass)
	{
		if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
			return {};

		auto cacheInvalidReference = [&](RE::BSGeometry* node) {
			ParticleLightReference invalidReference{};
			invalidReference.valid = false;
			invalidReference.configVersion = particleLights.configVersion;
			std::lock_guard<std::mutex> queueLock{ particleLightsQueueMutex };
			particleLightsReferences[node] = invalidReference;
			return invalidReference;
		};

		// see https://www.nexusmods.com/skyrimspecialedition/articles/1391
		auto shaderProperty = a_pass->shaderProperty->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get() ?
		                          static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty) :
		                          nullptr;
		if (!shaderProperty || shaderProperty->lightData)
			return {};

		auto material = shaderProperty->GetMaterial();
		if (!material)
			return {};

		bool billboard = a_pass->geometry->GetRTTI() != globals::rtti::NiParticleSystemRTTI.get();
		if (billboard) {
			auto parent = a_pass->geometry->parent;
			if (!parent || parent->GetRTTI() != globals::rtti::NiBillboardNodeRTTI.get())
				return {};
		}

		auto* node = a_pass->geometry;

		{
			std::lock_guard<std::mutex> queueLock{ particleLightsQueueMutex };
			auto it = particleLightsReferences.find(node);
			if (it != particleLightsReferences.end()) {
				if (it->second.configVersion == particleLights.configVersion)
					return it->second;
				particleLightsReferences.erase(it);
			}
		}

		if (material->sourceTexturePath.empty())
			return {};

		auto textureName = Util::GetLowercaseStem(material->sourceTexturePath.c_str(), ".dds");
		if (!textureName)
			return cacheInvalidReference(node);

		auto& configs = particleLights.particleLightConfigs;
		auto it = configs.find(*textureName);
		if (it == configs.end())
			return cacheInvalidReference(node);

		ParticleLights::Config config = it->second;
		bool hasGradientConfig = false;
		ParticleLights::GradientConfig gradientConfig{};
		if (!material->greyscaleTexturePath.empty()) {
			// A greyscale texture must resolve to a known gradient, or the reference is
			// invalid -- falling back to the base config here let ungated effects (e.g.
			// Spellforge) get lit and blow out depending on the NIF.
			const auto gradientName = Util::GetLowercaseStem(material->greyscaleTexturePath.c_str(), ".dds");
			if (!gradientName)
				return cacheInvalidReference(node);
			auto& gradientConfigs = particleLights.particleLightGradientConfigs;
			auto itGradient = gradientConfigs.find(*gradientName);
			if (itGradient == gradientConfigs.end())
				return cacheInvalidReference(node);
			hasGradientConfig = true;
			gradientConfig = itGradient->second;
		}

		ParticleLightReference reference{};
		reference.valid = true;
		reference.billboard = billboard;
		reference.applyEffectMaterialTint = true;
		reference.config = config;
		reference.hasGradientConfig = hasGradientConfig;
		reference.gradientConfig = gradientConfig;
		reference.baseColor = { 1, 1, 1, 1 };
		reference.configVersion = particleLights.configVersion;

		if (billboard) {
			bool hasVertexTint = false;
			float diffuseWeight = 1.0f;
			if (auto rendererData = a_pass->geometry->GetGeometryRuntimeData().rendererData) {
				if (auto triShape = a_pass->geometry->AsTriShape()) {
					diffuseWeight = BillboardDiffuseWeight(*triShape, *rendererData);
					const std::uint32_t vertexSize = rendererData->vertexDesc.GetSize();
					if (rendererData->vertexDesc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_COLORS) && rendererData->rawVertexData && vertexSize > 0u) {
						const std::uint32_t offset = rendererData->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_COLOR);
						const std::uint32_t vertexCount = static_cast<std::uint32_t>(triShape->GetTrishapeRuntimeData().vertexCount);

						VertexColor maxAlphaVertexColor{};
						if (TryGetMaxAlphaVertexColor(rendererData->rawVertexData, vertexSize, offset, vertexCount, maxAlphaVertexColor)) {
							reference.baseColor.red *= maxAlphaVertexColor.data[0] / 255.f;
							reference.baseColor.green *= maxAlphaVertexColor.data[1] / 255.f;
							reference.baseColor.blue *= maxAlphaVertexColor.data[2] / 255.f;
							hasVertexTint = true;
							if (shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexAlpha))
								reference.baseColor.alpha *= maxAlphaVertexColor.data[3] / 255.f;
						}
					}
				}
			}

			RE::NiColorA siblingEmissiveTint{};
			bool hasSiblingEmissiveTint = false;
			const bool vertexTintLooksWhite = hasVertexTint && IsNearWhiteTint(reference.baseColor);
			if (!hasVertexTint || vertexTintLooksWhite) {
				const float vertexAlpha = reference.baseColor.alpha;
				hasSiblingEmissiveTint = TryGetBillboardSiblingEmissiveTint(node, siblingEmissiveTint);
				const bool siblingTintIsNonWhite = hasSiblingEmissiveTint && !IsNearWhiteTint(siblingEmissiveTint);

				const RE::NiColorA materialEmissiveTint = BuildEffectMaterialEmissiveTint(material, shaderProperty);
				const float materialEmissiveLuma = GetEmissiveTintLuma(materialEmissiveTint);
				const bool hasMaterialEmissiveTint = materialEmissiveLuma > 1e-4f;
				const bool materialTintIsNonWhite = hasMaterialEmissiveTint && !IsNearWhiteTint(materialEmissiveTint);

				// Resolve the fallback tint from a single source so a white tint never gets re-tinted
				// from an adjacent emissive — that double-application produces washed-out particle lights.
				if (materialTintIsNonWhite || (hasMaterialEmissiveTint && !siblingTintIsNonWhite)) {
					reference.baseColor = { 1.0f, 1.0f, 1.0f, vertexAlpha };
				} else if (hasSiblingEmissiveTint) {
					reference.baseColor = siblingEmissiveTint;
					reference.applyEffectMaterialTint = false;
				} else {
					reference.baseColor = BuildBillboardFallbackTint(config, hasGradientConfig, gradientConfig);
					reference.applyEffectMaterialTint = true;
				}
				reference.baseColor.alpha = vertexAlpha;
			}
			reference.baseColor.alpha *= diffuseWeight;
		}

		{
			std::lock_guard<std::mutex> queueLock{ particleLightsQueueMutex };
			particleLightsReferences[node] = reference;
		}
		return reference;
	}

	bool Pipeline::CheckPass(RE::BSRenderPass* a_pass)
	{
		if (ownerEnabled && !*ownerEnabled)
			return true;
		const auto flags = passFlags.load(std::memory_order_acquire);
		if (!(flags & kEnabled) || !a_pass || !a_pass->geometry || !a_pass->shaderProperty)
			return true;

		auto shaderCache = globals::shaderCache;
		if (!shaderCache->IsEnabled())
			return true;

		return CheckParticleLightPass(a_pass, (flags & kCull) != 0);
	}

	bool Pipeline::CheckParticleLightPass(RE::BSRenderPass* a_pass, bool cull)
	{
		auto reference = GetParticleLightConfigs(a_pass);
		if (reference.valid) {
			if (AddParticleLight(a_pass, reference))
				return !(cull && reference.config.cull);
		}
		return true;
	}

	bool Pipeline::AddParticleLight(RE::BSRenderPass* a_pass, ParticleLightReference a_reference)
	{
		if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
			return false;

		auto shaderProperty = a_pass->shaderProperty->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get() ?
		                          static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty) :
		                          nullptr;
		if (!shaderProperty)
			return false;

		auto material = shaderProperty->GetMaterial();
		if (!material)
			return false;
		const auto& config = a_reference.config;

		RE::NiColorA color = a_reference.baseColor;
		if (a_reference.applyEffectMaterialTint) {
			const float tintScale = a_reference.billboard ? 1.0f : material->baseColorScale;
			color.red *= material->baseColor.red * tintScale;
			color.green *= material->baseColor.green * tintScale;
			color.blue *= material->baseColor.blue * tintScale;
			if (a_reference.billboard)
				color.alpha *= material->baseColorScale;

			if (auto emittance = shaderProperty->emittanceColor) {
				color.red *= emittance->red;
				color.green *= emittance->green;
				color.blue *= emittance->blue;
			}
		}

		if (a_reference.hasGradientConfig) {
			auto grey = float3(config.colorMult.red, config.colorMult.green, config.colorMult.blue).Dot(float3(ISLMath::kLuminanceRed, ISLMath::kLuminanceGreen, ISLMath::kLuminanceBlue));
			color.red *= grey * a_reference.gradientConfig.color.red;
			color.green *= grey * a_reference.gradientConfig.color.green;
			color.blue *= grey * a_reference.gradientConfig.color.blue;
		} else {
			color.red *= config.colorMult.red;
			color.green *= config.colorMult.green;
			color.blue *= config.colorMult.blue;
		}
		color.alpha *= material->baseColor.alpha;

		ParticleLightInfo info;
		info.billboard = a_reference.billboard;
		info.node.reset(a_pass->geometry);
		if (!info.billboard)
			LightingOwnership::CapturePayload(info.data, static_cast<RE::NiParticleSystem*>(a_pass->geometry)->GetParticlesRuntimeData().particleData);
		info.color = color;
		info.radiusMult = config.radiusMult;

		bool enqueued = false;
		{
			std::lock_guard<std::mutex> queueLock{ particleLightsQueueMutex };
			constexpr std::size_t kMaxQueuedParticleLights = static_cast<std::size_t>(MAX_LIGHTS) * 16u;
			enqueued = LightingOwnership::TryEnqueue(queuedParticleLights, info, kMaxQueuedParticleLights);
		}

		return enqueued;
	}

	void Pipeline::AppendLight(eastl::vector<LightData>& lightsData, LightData& light, const Settings& controls,
		const RE::NiPoint3& eye, bool publishBaselineLuminance)
	{
		if (lightsData.size() >= MAX_LIGHTS)
			return;

		static float& lightFadeStart = RE::Sky::GetLightLODStartFadeSquared();
		static float& lightFadeEnd = RE::Sky::GetLightLODEndFadeSquared();
		const float3 luminanceWeights = float3(ISLMath::kLuminanceRed, ISLMath::kLuminanceGreen, ISLMath::kLuminanceBlue);

		if (controls.MaxParticleDistance > 0.0f) {
			const float maxDistSq = controls.MaxParticleDistance * controls.MaxParticleDistance;
			const auto& pos = light.positionWS[0].data;  // camera-relative
			const float distSq = (pos.x * pos.x) + (pos.y * pos.y) + (pos.z * pos.z);
			if (distSq > maxDistSq)
				return;
		}

		const float distance = light.positionWS[0].data.Dot(light.positionWS[0].data) - light.radius * light.radius;

		float dimmer = 0.0f;
		// lightFadeEnd <= lightFadeStart guards a zero/negative denominator below
		// (equal engine globals would otherwise divide by zero → NaN into lighting).
		if (distance < lightFadeStart || lightFadeEnd == 0.0f || lightFadeEnd <= lightFadeStart)
			dimmer = 1.0f;
		else if (distance <= lightFadeEnd)
			dimmer = 1.0f - ((distance - lightFadeStart) / (lightFadeEnd - lightFadeStart));
		else
			dimmer = 0.0f;

		light.fade *= dimmer;
		const float luminanceScale = light.fade;
		if ((light.color.x + light.color.y + light.color.z) * luminanceScale > 1e-4 && light.radius > 1e-4) {
			light.invRadius = 1.f / light.radius;
			lightsData.push_back(light);

			if (publishBaselineLuminance && cachedParticleLights.size() < MAX_LIGHTS) {
				CachedParticleLight cachedParticleLight{};
				cachedParticleLight.grey = float3(light.color.x, light.color.y, light.color.z).Dot(luminanceWeights) * luminanceScale;
				cachedParticleLight.radius = light.radius;
				cachedParticleLight.position = {
					light.positionWS[0].data.x + eye.x,
					light.positionWS[0].data.y + eye.y,
					light.positionWS[0].data.z + eye.z
				};
				cachedParticleLights.push_back(cachedParticleLight);
			}
		}
	}

	void Pipeline::Collect(eastl::vector<LightData>& lightsData, const RE::NiPoint3* eyePositions, int eyeCount,
		void (*classify)(LightData&, const RE::NiAVObject&), bool directional)
	{
		const auto currentSettings = settings.load(std::memory_order_acquire);
		if (!currentSettings)
			return;
		const auto& controls = *currentSettings;
		const bool publishBaselineLuminance = classify == nullptr;
		std::unique_lock lock{ cachedParticleLightsMutex, std::defer_lock };
		if (publishBaselineLuminance) {
			lock.lock();
			cachedParticleLights.clear();
		}

		LightData clusteredLight{};
		uint32_t clusteredLights = 0;

		auto flushClusteredLight = [&]() {
			if (!clusteredLights)
				return;

			const float clusterCount = static_cast<float>(clusteredLights);
			clusteredLight.radius /= clusterCount;
			clusteredLight.positionWS[0].data /= clusterCount;
			clusteredLight.positionWS[1].data = clusteredLight.positionWS[0].data;

			if (eyeCount == 2) {
				// Second-eye cache is only populated in VR; read it only here.
				const auto eyePositionOffset = eyePositions[0] - eyePositions[1];
				clusteredLight.positionWS[1].data.x += eyePositionOffset.x;
				clusteredLight.positionWS[1].data.y += eyePositionOffset.y;
				clusteredLight.positionWS[1].data.z += eyePositionOffset.z;
			}

			clusteredLight.lightFlags.set(LightFlags::Simple);
			clusteredLight.lightFlags.set(LightFlags::Particle);
			AppendLight(lightsData, clusteredLight, controls, eyePositions[0], publishBaselineLuminance);

			clusteredLights = 0;
			clusteredLight = {};
		};

		// Baseline collection is render-thread-owned; native collection retains queue synchronization.
		std::unique_lock queueLock{ particleLightsQueueMutex, std::defer_lock };
		if (classify || directional)
			queueLock.lock();
		for (const auto& particleLight : currentParticleLights) {
			if (!particleLight.node)
				continue;
			if (directional)
				flushClusteredLight();

			if (!particleLight.billboard) {
				auto particleSystem = static_cast<RE::NiParticleSystem*>(particleLight.node.get());
				if (auto* particleData = LightingOwnership::PayloadForCollection(particleLight.data, particleSystem->GetParticlesRuntimeData().particleData)) {
					auto& particleSystemRuntimeData = particleSystem->GetParticleSystemRuntimeData();
					auto& particleRuntimeData = particleData->GetParticlesRuntimeData();

					if (!particleRuntimeData.radii || !particleRuntimeData.sizes || !particleRuntimeData.positions)
						continue;

					std::uint32_t numVertices = static_cast<std::uint32_t>(particleData->GetActiveVertexCount());
					const std::uint32_t runtimeMaxVertices = static_cast<std::uint32_t>(particleData->maxNumVertices);
					const std::uint32_t runtimeNumVertices = static_cast<std::uint32_t>(particleRuntimeData.numVertices);
					if (runtimeMaxVertices == 0)
						continue;
					numVertices = std::min(numVertices, runtimeMaxVertices);
					if (runtimeNumVertices > 0)
						numVertices = std::min(numVertices, runtimeNumVertices);

					std::uint32_t maxPerEmitter = static_cast<std::uint32_t>(std::max(1, controls.MaxParticlesPerEmitter));
					if (numVertices > maxPerEmitter)
						numVertices = maxPerEmitter;

					for (std::uint32_t p = 0; p < numVertices; p++) {
						float radius = particleRuntimeData.radii[p] * particleRuntimeData.sizes[p];

						auto initialPosition = particleRuntimeData.positions[p];
						if (!particleSystemRuntimeData.isWorldspace) {
							// First-person meshes report a scaled model bound vs world bound mismatch.
							if ((particleLight.node->GetModelData().modelBound.radius * particleLight.node->world.scale) != particleLight.node->worldBound.radius) {
								const auto& center = particleLight.node->worldBound.center;
								initialPosition = { initialPosition.x + center.x, initialPosition.y + center.y, initialPosition.z + center.z };
							} else {
								const auto& translate = particleLight.node->world.translate;
								initialPosition = { initialPosition.x + translate.x, initialPosition.y + translate.y, initialPosition.z + translate.z };
							}
						}

						RE::NiPoint3 positionWS{
							initialPosition.x - eyePositions[0].x,
							initialPosition.y - eyePositions[0].y,
							initialPosition.z - eyePositions[0].z
						};

						if (clusteredLights) {
							auto averageRadius = clusteredLight.radius / (float)clusteredLights;
							float radiusDiff = abs(averageRadius - radius);

							auto averagePosition = clusteredLight.positionWS[0].data / (float)clusteredLights;
							float positionDiff = positionWS.GetDistance({ averagePosition.x, averagePosition.y, averagePosition.z });

							if ((radiusDiff + positionDiff) > controls.ParticleClusterThreshold ||
								!controls.EnableParticleLightsOptimization) {
								flushClusteredLight();
							}
						}

						float alpha = particleLight.color.alpha;
						float3 color{
							particleLight.color.red,
							particleLight.color.green,
							particleLight.color.blue
						};
						if (particleRuntimeData.color) {
							alpha *= particleRuntimeData.color[p].alpha;
							color.x *= particleRuntimeData.color[p].red;
							color.y *= particleRuntimeData.color[p].green;
							color.z *= particleRuntimeData.color[p].blue;
						}
						color = Saturation(color, controls.ParticleLightsSaturation);
						Feature::ApplyPointLightColorOverrides(color);
						if (classify && !clusteredLights)
							classify(clusteredLight, *particleLight.node);
						clusteredLight.color += color * alpha * controls.ParticleBrightness;

						clusteredLight.radius += radius * particleLight.radiusMult * controls.ParticleRadius;

						clusteredLight.positionWS[0].data.x += positionWS.x;
						clusteredLight.positionWS[0].data.y += positionWS.y;
						clusteredLight.positionWS[0].data.z += positionWS.z;

						clusteredLights++;
					}
				}
			} else {
				LightData light{};

				light.color.x = particleLight.color.red;
				light.color.y = particleLight.color.green;
				light.color.z = particleLight.color.blue;

				light.color = Saturation(light.color, controls.ParticleLightsSaturation);
				Feature::ApplyPointLightColorOverrides(light.color);

				light.fade = particleLight.color.alpha * controls.BillboardBrightness;
				light.radius = particleLight.node->worldBound.radius * particleLight.radiusMult * controls.BillboardRadius;

				auto position = particleLight.node->world.translate;
				for (int eye = 0; eye < eyeCount; ++eye) {
					const auto relative = position - eyePositions[eye];
					light.positionWS[eye].data = float3{ relative.x, relative.y, relative.z };
				}

				light.lightFlags.set(LightFlags::Simple);
				light.lightFlags.set(LightFlags::Particle);
				if (classify)
					classify(light, *particleLight.node);

				AppendLight(lightsData, light, controls, eyePositions[0], publishBaselineLuminance);
			}
		}

		flushClusteredLight();
	}

	Pipeline::NativeSnapshot Pipeline::CaptureNative(const RE::NiPoint3& eye,
		void (*classify)(LightData&, const RE::NiAVObject&), bool directional)
	{
		ZoneScopedN("NativeLLF::ObserveParticles");
		NativeSnapshot result;
		result.controls = settings.load(std::memory_order_acquire);
		if (!result.controls || !result.controls->EnableParticleLights)
			return result;
		result.eye = eye;
		result.fadeStart = RE::Sky::GetLightLODStartFadeSquared();
		result.fadeEnd = RE::Sky::GetLightLODEndFadeSquared();
		result.directional = directional;
		const auto& controls = *result.controls;
		// The existing output and per-emitter caps define the worst-case
		// captured sample budget; no unbounded accumulation across frames.
		const size_t maxSamples = size_t(MAX_LIGHTS) * size_t(std::max(1, controls.MaxParticlesPerEmitter));
		size_t sampleCount = 0;
		std::scoped_lock lock(particleLightsQueueMutex);
		result.emitters.reserve(std::min<size_t>(currentParticleLights.size(), MAX_LIGHTS));
		// Several render passes can enqueue the same geometry. Preserve baseline
		// expansion but count its physical emitter only once for shadow promotion.
		struct GeometrySamples
		{
			bool billboard = false, hasColor = false;
			const RE::NiPSysData* payload = nullptr;
			std::vector<NativeSample> samples;
		};
		std::unordered_map<const RE::NiAVObject*, uint32_t> emitterOrdinals;
		std::unordered_map<const RE::NiAVObject*, GeometrySamples> geometrySamples;
		for (const auto& observed : currentParticleLights) {
			if (!observed.node)
				continue;
			auto* system = observed.billboard ? nullptr : static_cast<RE::NiParticleSystem*>(observed.node.get());
			auto* data = system ? LightingOwnership::PayloadForCollection(observed.data, system->GetParticlesRuntimeData().particleData) : nullptr;
			if (!observed.billboard && !data)
				continue;
			if (sampleCount >= maxSamples)
				break;
			NativeEmitter emitter;
			emitter.sourceOrdinal = emitterOrdinals.try_emplace(observed.node.get(), uint32_t(emitterOrdinals.size())).first->second;
			emitter.billboard = observed.billboard;
			emitter.radiusMultiplier = observed.radiusMult;
			if (classify) {
				LightData classified{};
				classify(classified, *observed.node);
				emitter.nativeSpot = classified.nativeSpot;
				emitter.lightFlags = classified.lightFlags;
				emitter.fade = classified.fade;
			}
			const auto [found, inserted] = geometrySamples.try_emplace(observed.node.get());
			auto& captured = found->second;
			if (inserted || captured.billboard != observed.billboard || captured.payload != data) {
				captured = {};
				captured.billboard = observed.billboard;
				captured.payload = data;
				const auto& node = *observed.node;
				if (observed.billboard) {
					const auto& p = node.world.translate;
					captured.samples.push_back({ { p.x, p.y, p.z }, {}, node.worldBound.radius });
				} else {
					auto& raw = data->GetParticlesRuntimeData();
					if (!raw.radii || !raw.sizes || !raw.positions || !data->maxNumVertices)
						continue;
					uint32_t count = std::min(uint32_t(data->GetActiveVertexCount()), uint32_t(data->maxNumVertices));
					if (raw.numVertices)
						count = std::min(count, uint32_t(raw.numVertices));
					count = std::min(count, uint32_t(std::max(1, controls.MaxParticlesPerEmitter)));
					count = uint32_t(std::min<size_t>(count, maxSamples - sampleCount));
					if (!count)
						continue;
					RE::NiPoint3 origin{};
					if (!system->GetParticleSystemRuntimeData().isWorldspace) {
						origin = (observed.node->GetModelData().modelBound.radius * node.world.scale) != node.worldBound.radius ?
						             node.worldBound.center :
						             node.world.translate;
					}
					captured.hasColor = raw.color != nullptr;
					captured.samples.reserve(count);
					for (uint32_t i = 0; i < count; ++i) {
						const auto p = raw.positions[i] + origin;
						NativeSample sample{ { p.x, p.y, p.z }, {}, raw.radii[i] * raw.sizes[i] };
						if (captured.hasColor) {
							sample.emission = { raw.color[i].red, raw.color[i].green, raw.color[i].blue };
							sample.alpha = raw.color[i].alpha;
						}
						captured.samples.push_back(sample);
					}
				}
			}
			const size_t count = std::min(captured.samples.size(), maxSamples - sampleCount);
			if (!count)
				continue;
			emitter.samples.reserve(count);
			if (observed.billboard) {
				auto color = Saturation({ observed.color.red, observed.color.green, observed.color.blue }, controls.ParticleLightsSaturation);
				Feature::ApplyPointLightColorOverrides(color);
				emitter.fade = observed.color.alpha;
				emitter.samples.push_back({ captured.samples.front().position, color, captured.samples.front().radius });
			} else {
				for (size_t i = 0; i < count; ++i) {
					const auto& sample = captured.samples[i];
					float alpha = observed.color.alpha;
					float3 color{ observed.color.red, observed.color.green, observed.color.blue };
					if (captured.hasColor) {
						alpha *= sample.alpha;
						color.x *= sample.emission.x;
						color.y *= sample.emission.y;
						color.z *= sample.emission.z;
					}
					color = Saturation(color, controls.ParticleLightsSaturation);
					// Feature overrides remain on the observation boundary.
					Feature::ApplyPointLightColorOverrides(color);
					emitter.samples.push_back({ sample.position, color, sample.radius, alpha });
				}
			}
			sampleCount += emitter.samples.size();
			if (!emitter.samples.empty())
				result.emitters.push_back(std::move(emitter));
		}
		TracyPlot("NativeLLF.particleGeometryObservations", int64_t(geometrySamples.size()));
		TracyPlot("NativeLLF.particleEmitterObservations", int64_t(result.emitters.size()));
		return result;
	}

	std::vector<Pipeline::LightData> Pipeline::ExpandNative(const NativeSnapshot& input,
		std::vector<std::vector<uint32_t>>* provenance)
	{
		ZoneScopedN("NativeLLF::ExpandParticles");
		std::vector<LightData> result;
		if (!input.controls || !input.controls->EnableParticleLights)
			return result;
		const auto& controls = *input.controls;
		result.reserve(std::min<size_t>(input.emitters.size(), MAX_LIGHTS));
		const float3 eye{ input.eye.x, input.eye.y, input.eye.z };
		const auto append = [&](LightData light, float3 world, const std::vector<uint32_t>& members) {
			if (result.size() >= MAX_LIGHTS || !std::isfinite(light.radius) || light.radius <= 1e-4f)
				return;
			const auto relative = world - eye;
			const float distanceSquared = relative.Dot(relative);
			if (!std::isfinite(distanceSquared) ||
				(controls.MaxParticleDistance > 0.0f && distanceSquared > controls.MaxParticleDistance * controls.MaxParticleDistance))
				return;
			const float distance = distanceSquared - light.radius * light.radius;
			float dimmer = 0.0f;
			if (distance < input.fadeStart || input.fadeEnd == 0.0f || input.fadeEnd <= input.fadeStart)
				dimmer = 1.0f;
			else if (distance <= input.fadeEnd)
				dimmer = 1.0f - (distance - input.fadeStart) / (input.fadeEnd - input.fadeStart);
			light.fade *= dimmer;
			if ((light.color.x + light.color.y + light.color.z) * light.fade <= 1e-4f)
				return;
			light.invRadius = 1.0f / light.radius;
			light.lightFlags.set(LightFlags::Simple);
			light.lightFlags.set(LightFlags::Particle);
			light.positionWS[0].data = world;
			light.positionWS[1].data = world;
			result.push_back(light);
			if (provenance)
				provenance->push_back(members);
		};
		LightData cluster{};
		std::vector<uint32_t> members;
		DX12Native::FullShadowDetail::PeakEmission peak;
		float3 positionSum{};
		uint32_t count = 0;
		const auto flush = [&] {
			if (!count)
				return;
			cluster.radius /= float(count);
			peak.Apply(cluster);
			append(cluster, positionSum / float(count) + eye, members);
			members.clear();
			cluster = {};
			peak = {};
			positionSum = {};
			count = 0;
		};
		for (const auto& emitter : input.emitters) {
			const uint32_t ordinal = emitter.sourceOrdinal;
			if (result.size() >= MAX_LIGHTS)
				break;
			if (input.directional)
				flush();
			for (const auto& sample : emitter.samples) {
				if (emitter.billboard) {
					auto light = emitter.MakeLight();
					light.color = sample.emission;
					light.fade *= controls.BillboardBrightness;
					light.radius = sample.radius * emitter.radiusMultiplier * controls.BillboardRadius;
					append(light, sample.position, std::vector<uint32_t>{ ordinal });
					continue;
				}
				if (count) {
					const auto average = positionSum / float(count);
					const auto delta = (sample.position - eye) - average;
					const float radiusDiff = std::abs(cluster.radius / float(count) - sample.radius);
					if (radiusDiff + std::sqrt(delta.Dot(delta)) > controls.ParticleClusterThreshold ||
						!controls.EnableParticleLightsOptimization)
						flush();
				}
				if (!count)
					cluster = emitter.MakeLight();
				peak.Consider(sample.emission * sample.alpha * controls.ParticleBrightness, emitter.fade);
				if (members.empty() || members.back() != ordinal)
					members.push_back(ordinal);
				cluster.radius += sample.radius * emitter.radiusMultiplier * controls.ParticleRadius;
				positionSum += sample.position - eye;
				++count;
			}
		}
		flush();
		return result;
	}

}
