#pragma once

#include "Feature.h"
#include <atomic>
#include <exception>

namespace ScreenSpacePhysicalParticles::Core
{
	class ParticleRuntime;
	struct DiagnosticsSnapshot;
}

namespace ScreenSpacePhysicalParticles
{
	/** @brief Bounds shared by the SSPP settings sliders and the code that clamps the persisted values. */
	namespace SettingsLimits
	{
		inline constexpr int kRadialResolutionMin = 128, kRadialResolutionMax = 512;
		inline constexpr float kRadialRangeMin = 512.0F, kRadialRangeMax = 8192.0F;
		inline constexpr int kRadialRefreshMin = 1, kRadialRefreshMax = 300;
		inline constexpr int kHeightResolutionMin = 256, kHeightResolutionMax = 1024;
		inline constexpr float kActorRadiusMin = 128.0F, kActorRadiusMax = 8192.0F;
		inline constexpr float kCapturePauseSpeedMax = 10000.0F;
		inline constexpr float kEmitterDistanceMax = 500.0F;
	}
}

/** @brief Owns the shared particle runtime, the collision captures and the wind field that features emit through. */
struct ScreenSpacePhysicalParticlesFeature final : Feature
{
	struct Settings
	{
		bool enabled{ false };
		bool detailedProfiling{ false };
		int actorCoatingCount{ 50 };
		int actorCollisionCount{ 16 };
		float actorCollisionRadius{ 2048.0F };
		float actorCoatingRadius{ 4096.0F };
		std::int32_t particleCapacity{ 65536 };
		float maximumEmitterDistanceMeters{ 0.0F };
		std::int32_t orthographicResolution{ 1024 };
		float capturePauseSpeed{ 1500.0F };
		int radialDepthResolution{ 256 };
		int radialDepthRefreshFrames{ 30 };
		float radialDepthRange{ 4096.0F };
	};

	std::string GetName() override { return "Screen Space Physical Particles"; }
	std::string GetDisplayName() override
	{
		return T("feature.screen_space_physical_particles.name", "Physical Particles");
	}
	std::string GetShortName() override { return "ScreenSpacePhysicalParticles"; }
	bool SupportsVR() override { return true; }
	std::string_view GetShaderDefineName() override { return "SCREEN_SPACE_PHYSICAL_PARTICLES"; }
	bool HasShaderDefine(RE::BSShader::Type type) override { return type == RE::BSShader::Type::Lighting || type == RE::BSShader::Type::Grass; }
	std::string_view GetCategory() const override { return FeatureCategories::kParticles; }
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;
	/** @brief True while particle frames are being simulated and drawn. */
	[[nodiscard]] bool SimulationActive() const noexcept { return IsEnabled() && simulationActive; }
	/** @brief True while collision is captured around the player. */
	[[nodiscard]] bool CapturesActive() const noexcept { return IsEnabled() && capturesActive; }
	/** @brief True while the wind field is running. */
	[[nodiscard]] bool FieldsActive() const noexcept { return IsEnabled() && fieldsActive; }

	void SetupResources() override;
	void PostPostLoad() override;
	void DataLoaded() override;
	void Reset() override;
	void Prepass() override;
	void OnBeforeBlendedDecals() override;
	void BeforeDeferredComposite() override;
	// Draws forward particle classes after deferred lighting without resimulating.
	void PostComposite() override;
	void PostWorld() override;
	bool WantsRenderPassSkipHook() const override { return true; }
	bool ShouldSkipRenderPass(const RE::BSRenderPass* a_pass) override;
	void OnSceneTransitionReset(bool a_opening) override;
	void GameLoaded() override;
	void ClearShaderCache() override;
	void DrawSettings() override;
	void LoadSettings(json& a_json) override;
	void SaveSettings(json& a_json) override;
	void RestoreDefaultSettings() override;
	/** @brief Registers devbench commands and queries that drive and read the shared particle runtime. */
	void RegisterUxActions() override;
	/** @brief Queues the white debug burst in front of the player; false when the runtime rejects it. */
	bool EmitDebugBurst();

	Settings settings{};
	/** @brief True when the feature is loaded, enabled and has not failed at runtime. */
	bool IsEnabled() const noexcept { return loaded && enabled.load(std::memory_order_acquire) && !runtimeFailed.load(std::memory_order_acquire); }
	/** @brief Enables or disables the feature and resets the runtime when that changes. */
	void SetEnabled(bool a_enabled);
	std::int32_t particleCapacityDraft{ 65536 };
	bool debugBurstRejected{};

private:
	/** @brief Draws the actor coating limits and their VRAM estimate. */
	void DrawActorCoatingPage();
	/** @brief Logs one render-hook failure and latches runtimeFailed so later frames skip the feature. */
	void FailRenderHook(const char* a_hook, const char* a_reason) noexcept;
	/** @brief Runs a render hook body, converting any exception into a latched failure instead of a crash. */
	template <class Body>
	void RunRenderHook(const char* a_hook, Body&& a_body) noexcept
	{
		try {
			a_body();
		} catch (const std::exception& error) {
			FailRenderHook(a_hook, error.what());
		} catch (...) {
			FailRenderHook(a_hook, "unknown error");
		}
	}
	/** @brief Draws the wind field settings owned by EnvironmentalFields. */
	void DrawWindFieldPage();
	/** @brief Draws the native particle settings owned by NativeParticles. */
	void DrawNativeParticlesPage();
	/** @brief Draws the global particle capacity and per-feature occupancy. */
	void DrawBudgetsPage();
	/** @brief Draws profiling, stress-test and particle diagnostics controls. */
	void DrawDiagnosticsPage();
	/** @brief Draws the collision capture controls and preview maps. */
	void DrawCollisionCapturesPage();
	/** @brief Draws the capture resolutions, ranges and pause speed. */
	void DrawCollisionCaptureControls();
	/** @brief Draws the collision preview cards and world markers. */
	void DrawCollisionPreviews();
	/** @brief Draws pool totals, accounting state and warning rows. */
	void DrawPoolOverview(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics);
	/** @brief Draws allocation, burst and ratio counters since reset. */
	void DrawPoolEmissionSection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics, std::uint64_t a_activeCount);
	/** @brief Draws simulation-class and persistent-list activity. */
	void DrawSimulationPersistenceSection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics);
	/** @brief Draws collision query, hit and response tables. */
	void DrawCollisionQueriesSection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics);
	/** @brief Draws live emitter counts and cumulative emission counters. */
	void DrawEmitterPressureSection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics);
	/** @brief Draws lifecycle, event-route and error counters. */
	void DrawLifecycleEventsSection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics);
	/** @brief Draws the renderer registry and global render counters. */
	void DrawRendererRegistrySection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics);
	/** @brief Draws per-pass GPU and CPU timings aggregated from the profiler. */
	void DrawPerformanceTimingsSection();
	std::atomic_bool enabled{ settings.enabled };
	std::atomic_bool runtimeFailed{};
	bool collisionPreviewsRequested{};
	// Updates the capture gate from player travel during unpaused game time.
	void UpdateCaptureMotion(float a_deltaTime);
	RE::NiPoint3 previousCapturePosition{};
	std::uint32_t captureSceneKey{};
	float captureTravelSpeed{}, captureResumeDelay{};
	bool capturePaused{};
	bool preDecalFramePrepared{};
	bool preDecalFrameReady{};
	/** @brief Whether this frame simulates and draws particles; false once nothing is left to simulate or fade. */
	bool simulationActive{ true };
	/** @brief Whether this frame captures collision around the player. */
	bool capturesActive{ true };
	/** @brief Whether this frame advances the wind field. */
	bool fieldsActive{ true };
	/** @brief Decides which parts run this frame; true when PrepareFrameAndCaptureCollisions needs an isolated context. */
	bool PlanFrame(ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime);
	bool PrepareFrameAndCaptureCollisions(ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime);
};
