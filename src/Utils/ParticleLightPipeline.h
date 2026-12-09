#pragma once

#include "ClusteredLightData.h"
#include "Features/LightLimitFix/ParticleLights.h"
#include "RE/N/NiPSysData.h"

#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace ParticleLighting
{
	inline constexpr float kParticleLightsSaturationMin = 1.0f;
	inline constexpr float kParticleLightsSaturationMax = 2.0f;
	inline constexpr float kParticleBrightnessMin = 0.0f;
	inline constexpr float kParticleBrightnessMax = 10.0f;
	inline constexpr float kParticleRadiusMin = 0.0f;
	inline constexpr float kParticleRadiusMax = 10.0f;
	inline constexpr float kBillboardBrightnessMin = 0.0f;
	inline constexpr float kBillboardBrightnessMax = 10.0f;
	inline constexpr float kBillboardRadiusMin = 0.0f;
	inline constexpr float kBillboardRadiusMax = 10.0f;
	inline constexpr float kParticleClusterThresholdMin = 8.0f;
	inline constexpr float kParticleClusterThresholdMax = 128.0f;
	inline constexpr int kMaxParticlesPerEmitterMin = 32;
	inline constexpr int kMaxParticlesPerEmitterMax = 2048;
	inline constexpr float kMaxParticleDistanceMin = 0.0f;
	inline constexpr float kMaxParticleDistanceMax = 20000.0f;

	struct Settings
	{
		bool EnableParticleLights = true;
		bool EnableParticleLightsCulling = true;
		bool EnableParticleLightsDetection = true;
		bool EnableParticleLightsOptimization = true;
		float ParticleLightsSaturation = 1.0f;
		float ParticleBrightness = 1.0f;
		float ParticleRadius = 1.0f;
		float BillboardBrightness = 1.0f;
		float BillboardRadius = 1.0f;
		float ParticleClusterThreshold = 32.0f;
		int MaxParticlesPerEmitter = 256;
		float MaxParticleDistance = 6000.0f;
		bool operator==(const Settings&) const = default;
	};

	/** @brief Keep particle controls within their supported ranges. */
	void Sanitize(Settings& settings);

	class Pipeline
	{
	public:
		using LightData = ClusteredLighting::LightData;

		/** @brief Load particle INI rules and select this runtime's render-pass collector. */
		void Install(const bool* enabled = nullptr);
		/** @brief Publish particle controls for render and gameplay callbacks. */
		void Configure(const Settings& settings);
		/** @brief Retire the last batch of emitter references and promote the queued batch. */
		void AdvanceFrame();
		/** @brief Release both emitter batches when their scene is retired. */
		void ClearEmitters();
		/** @brief Collect a recognized emitter, returning whether its pass should draw. */
		bool CheckPass(RE::BSRenderPass* pass);
		/** @brief Expand captured emitters relative to the frame's eye positions. */
		void Collect(eastl::vector<LightData>& lights, const RE::NiPoint3* eyePositions, int eyeCount);
		/** @brief Add baseline particle contributions to the gameplay light result. */
		void AddBaselineLuminance(RE::NiPoint3& target, int& hits, float& luminance);
		/** @brief Reset the baseline gameplay publication when a render frame has no scene. */
		void ClearBaselineLuminance();
		uint32_t EmitterCount() const { return emitterCount.load(std::memory_order_relaxed); }
		bool DetectionEnabled() const;

	private:
		using LightFlags = PointLightFlags::Flags;
		static constexpr uint32_t MAX_LIGHTS = ClusteredLighting::kMaxLights;

		struct CachedParticleLight
		{
			float grey;
			RE::NiPoint3 position;
			float radius;
		};

		struct ParticleLightInfo
		{
			bool billboard;
			RE::NiPointer<RE::BSGeometry> node;
			RE::NiPointer<RE::NiPSysData> data;
			RE::NiColorA color;
			float radiusMult = 1.0f;
		};

		struct ParticleLightReference
		{
			bool valid = false;
			bool billboard = false;
			// keeps billboard effect-material/emittance tint after detection
			bool applyEffectMaterialTint = true;
			ParticleLights::Config config{};
			bool hasGradientConfig = false;
			ParticleLights::GradientConfig gradientConfig{};
			RE::NiColorA baseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
			std::uint64_t configVersion = 0;
		};

		ParticleLights particleLights;
		const bool* ownerEnabled = nullptr;

		eastl::hash_map<RE::BSGeometry*, ParticleLightReference> particleLightsReferences;
		eastl::vector<ParticleLightInfo> queuedParticleLights;
		// Promoted and consumed only on the render thread; producers touch only the queued batch.
		eastl::vector<ParticleLightInfo> currentParticleLights;
		std::mutex particleLightsQueueMutex;

		std::shared_mutex cachedParticleLightsMutex;
		eastl::vector<CachedParticleLight> cachedParticleLights;

		// Render-pass checks use one scalar load; full settings are copied only during collection.
		static constexpr uint32_t kEnabled = 1u, kCull = 2u, kDetect = 4u;
		std::atomic<uint32_t> passFlags{ kEnabled | kCull | kDetect };
		std::mutex settingsMutex;
		Settings settings{};
		std::atomic<uint32_t> emitterCount{ 0 };
		[[msvc::noinline]] bool CheckParticleLightPass(RE::BSRenderPass* pass, bool cull);
		ParticleLightReference GetParticleLightConfigs(RE::BSRenderPass* pass);
		bool AddParticleLight(RE::BSRenderPass* pass, ParticleLightReference reference);
		void AppendLight(eastl::vector<LightData>& lights, LightData& light, const Settings& controls,
			const RE::NiPoint3& eye);
	};

	/** @brief Submit one draw to the active engine particle-light collector. */
	bool ShouldDrawPass(RE::BSRenderPass* pass);
}
