#pragma once

#include "ClusteredLightData.h"
#include "Features/LightLimitFix/ParticleLights.h"
#include "RE/N/NiPSysData.h"

#include <atomic>
#include <memory>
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
		void Collect(eastl::vector<LightData>& lights, const RE::NiPoint3* eyePositions, int eyeCount,
			void (*classify)(LightData&, const RE::NiAVObject&) = nullptr, bool directional = false);
		// Native observation captures only values while the engine owns its scene.
		// Expansion, grouping and LOD are pure CPU work on the native executor.
		struct NativeSample
		{
			float3 position{}, emission{};
			float radius = 0.0f, alpha = 1.0f;
		};
		struct NativeEmitter
		{
			std::vector<NativeSample> samples;
			uint32_t sourceOrdinal = 0;
			// Only the classification and initial fade belong to an observed
			// emitter. Keep the aligned GPU record out of the CPU snapshot.
			float4 nativeSpot{};
			decltype(LightData::lightFlags) lightFlags{};
			float fade = 1.0f, radiusMultiplier = 1.0f;
			bool billboard = false;

			LightData MakeLight() const
			{
				LightData light{};
				light.nativeSpot = nativeSpot;
				light.lightFlags = lightFlags;
				light.fade = fade;
				return light;
			}
		};
		struct NativeSnapshot
		{
			std::shared_ptr<const Settings> controls;
			RE::NiPoint3 eye{};
			float fadeStart = 0.0f, fadeEnd = 0.0f;
			bool directional = false;
			std::vector<NativeEmitter> emitters;
		};
		NativeSnapshot CaptureNative(const RE::NiPoint3& eye,
			void (*classify)(LightData&, const RE::NiAVObject&), bool directional);
		static std::vector<LightData> ExpandNative(const NativeSnapshot& input,
			std::vector<std::vector<uint32_t>>* provenance = nullptr);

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
		// Baseline batches are promoted and consumed on the render thread; native capture synchronizes access.
		eastl::vector<ParticleLightInfo> currentParticleLights;
		std::mutex particleLightsQueueMutex;

		std::shared_mutex cachedParticleLightsMutex;
		eastl::vector<CachedParticleLight> cachedParticleLights;

		static constexpr uint32_t kEnabled = 1u, kCull = 2u, kDetect = 4u;
		std::atomic<uint32_t> passFlags{ 0 };
		std::mutex settingsMutex;
		std::atomic<std::shared_ptr<const Settings>> settings;
		std::atomic<uint32_t> emitterCount{ 0 };
		[[msvc::noinline]] bool CheckParticleLightPass(RE::BSRenderPass* pass, bool cull);
		ParticleLightReference GetParticleLightConfigs(RE::BSRenderPass* pass);
		bool AddParticleLight(RE::BSRenderPass* pass, ParticleLightReference reference);
		void AppendLight(eastl::vector<LightData>& lights, LightData& light, const Settings& controls,
			const RE::NiPoint3& eye, bool publishBaselineLuminance);
	};

	/** @brief Submit one draw to the active engine particle-light collector. */
	bool ShouldDrawPass(RE::BSRenderPass* pass);
}
