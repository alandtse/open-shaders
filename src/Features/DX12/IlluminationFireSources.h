#pragma once

#include "../../../package/Shaders/Common/IlluminationMaterialFlags.hlsli"
#include "IlluminationFirePolicy.h"
#include "RE/B/BSEffectShaderMaterial.h"
#include "RE/B/BSGeometry.h"
#include "RE/B/BSRenderPass.h"
#include "RE/N/NiNode.h"
#include "RE/N/NiPSysData.h"
#include "RE/N/NiParticleSystem.h"

namespace DX12
{
	/** @brief Snapshot live flame draws without retaining any scene or particle storage. */
	class FireSources
	{
	public:
		void Clear() { batch.Clear(); }
		[[nodiscard]] std::span<const FireSource> Get() const { return batch.Get(); }

		/** @brief Accept only a classified flame that the volume pass can replace this frame. */
		[[nodiscard]] bool Capture(const RE::BSRenderPass& pass, uint32_t flags)
		{
			auto* geometry = pass.geometry;
			const auto* property = pass.shaderProperty;
			if (!(flags & kIlluminationFire) || !geometry || !property || geometry->GetAppCulled() ||
				geometry->GetGeometryRuntimeData().shaderProperty.get() != property ||
				!property->material || property->material->GetType() != RE::BSShaderMaterial::Type::kEffect)
				return false;
			const auto& effect = *static_cast<const RE::BSEffectShaderMaterial*>(property->material);
			const auto& color = effect.baseColor;
			const float scale = geometry->world.scale;
			if (!Util::AreFinite(scale, color.alpha, effect.baseColorScale) ||
				scale <= Util::kNearZeroScaleEpsilon || color.alpha <= 0 || effect.baseColorScale <= 0)
				return false;
			const bool candle = (flags & kIlluminationCandle) != 0;
			FireVolume volume;
			if (auto* particles = geometry->AsParticlesGeom()) {
				auto* system = netimmerse_cast<RE::NiParticleSystem*>(particles);
				if (!system || geometry->GetType() != RE::BSGeometry::Type::kParticles)
					return false;
				volume = ParticleVolume(*system, candle);
			} else {
				if (geometry->GetType() != RE::BSGeometry::Type::kTriShape || geometry->GetGeometryRuntimeData().skinInstance)
					return false;
				const auto& bounds = geometry->worldBound;
				volume = StaticFireVolume({ bounds.center.x, bounds.center.y, bounds.center.z }, bounds.radius, scale, candle);
			}
			volume.opacity *= std::min(color.alpha, 1.0f);
			const float brightness = std::min(effect.baseColorScale, 1.0f);
			return batch.Add(reinterpret_cast<uintptr_t>(geometry), volume, float3(color.red, color.green, color.blue) * brightness, candle);
		}

	private:
		[[nodiscard]] static FireVolume ParticleVolume(RE::NiParticleSystem& system, bool candle)
		{
			auto* data = system.GetParticlesRuntimeData().particleData.get();
			if (!data || !system.parent)
				return {};
			const auto& particles = data->GetParticlesRuntimeData();
			const auto& simulation = data->GetPSysRuntimeData();
			const auto& state = system.GetParticleSystemRuntimeData();
			const auto count = FireParticles::ActiveCount(data->GetActiveVertexCount(), particles.numVertices, data->maxNumVertices,
				simulation.addedParticleCount, simulation.addedParticlesBase);
			if (!count || state.resetSystem || !simulation.particleInfo || !particles.positions || !particles.radii)
				return {};

			// World-space systems reset their own translation while the emitter parent stays at the fuel bed.
			const auto& origin = state.isWorldspace ? system.parent->world.translate : system.world.translate;
			FireParticles plume({ origin.x, origin.y, origin.z });
			for (uint32_t i = 0; i < count; ++i) {
				const auto& info = simulation.particleInfo[i];
				const auto position = system.world * particles.positions[i];
				plume.Sample({ position.x, position.y, position.z }, system.world.scale * particles.radii[i],
					particles.sizes ? particles.sizes[i] : 1.0f, particles.color ? particles.color[i].alpha : 1.0f,
					info.age, info.lifespan);
			}
			return plume.Resolve(candle);
		}

		FireBatch<kFireCapacity> batch;
	};
}
