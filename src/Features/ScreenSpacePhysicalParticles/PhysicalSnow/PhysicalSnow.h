#pragma once

#include "Features/SnowAccumulation.h"

#include "../Actors/CoatingChannel.h"
#include "Buffer.h"
#include "Feature.h"
#include "Features/ScreenSpacePhysicalParticles/Core/IdleTracker.h"
#include "Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.h"
#include "SnowWeather.h"
#include "Utils/AsyncShaderSet.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <winrt/base.h>

struct PhysicalSnow final :
    Feature,
    ScreenSpacePhysicalParticles::Core::IParticleRuntimeObserver,
    ScreenSpacePhysicalParticles::ICoatingChannelProvider
{
public:
	struct Settings : PhysicalSnowWeather::Properties
	{
		bool enabled{ true };
		SnowTransport::Options accumulation{};
		std::uint32_t maximumParticles{ 65536U };
		std::uint32_t maximumSettledParticles{ 524288U };
		float spawnRadiusMeters{ 10.0F };
		float spawnHeightMeters{ 8.0F };
	};

	std::string GetName() override { return "Physical Snow"; }
	std::string GetDisplayName() override
	{
		return T("feature.physical_snow.name", "Physical Snow");
	}
	std::string GetShortName() override { return "PhysicalSnow"; }
	bool SupportsVR() override { return true; }
	std::string_view GetCategory() const override { return FeatureCategories::kParticles; }

	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;
	/** @brief Registers the snow renderer, terminal storage and runtime profiles. */
	void SetupResources() override;
	/** @brief Installs the native snow technique suppression hook. */
	void PostPostLoad() override;
	/** @brief True while vanilla snowfall is replaced this frame. */
	bool SuppressNativeSnow() const noexcept { return suppressNativeSnow.load(std::memory_order_acquire); }
	/** @brief Refreshes weather, emitter placement and render resources before world rendering. */
	void EarlyPrepass() override;
	/** @brief Stops the snowfall and re-arms a runtime reset on the render thread. */
	void OnRuntimeReset() override;
	/** @brief Drops the cached snow shaders. */
	void ClearShaderCache() override;
	/** @brief Draws the snow settings pages. */
	void DrawSettings() override;
	/** @brief Registers the devbench diagnostic snow burst. */
	void RegisterUxActions() override;
	/** @brief Applies saved settings, clamping every value. */
	void LoadSettings(json& a_json) override;
	/** @brief Serializes every snow setting. */
	void SaveSettings(json& a_json) override;
	/** @brief Restores every snow setting to its default. */
	void RestoreDefaultSettings() override;

	PhysicalSnow();
	~PhysicalSnow();

	Settings settings{};
	/** @brief Queues a diagnostic burst at origin, or above the player's head when origin is empty. */
	void RequestDiagnosticBurst(std::optional<RE::NiPoint3> origin = std::nullopt)
	{
		std::lock_guard lock(diagnosticMutex);
		diagnosticOrigin = origin;
		diagnosticBurst.store(true);
	}
	ScreenSpacePhysicalParticles::CoatingChannelState CoatingState() const noexcept override;

private:
	struct alignas(16) RenderCB
	{
		float currentTime{};
		std::uint32_t waterPass{};
		std::uint32_t visibleSegmentBase{};
		std::uint32_t particleCapacity{};

		float meltExpansion{ 1.0F };
		float opacity{ 1.0F };
		float roughness{ 0.55F };
		float transmission{ 0.30F };
		float stretch{ 1.0F };
		float brightness{ 1.0F }, density{ 2.0F }, cameraDelta{};

		std::uint32_t sceneGammaTarget{};
		float viewportHeight{};
		std::uint32_t pad0[2]{};

		float sparkle{ 1.0F };
		float pad1[3]{};
	};
	STATIC_ASSERT_ALIGNAS_16(RenderCB);

	class Renderer;
	class TerminalStorage final : public ScreenSpacePhysicalParticles::Core::IGPUEventConsumer
	{
	public:
		explicit TerminalStorage(PhysicalSnow& a_owner) :
			owner(a_owner) {}
		/** @brief One settled pool's current record and argument SRVs, borrowed from this storage. */
		struct PoolBinding
		{
			ID3D11ShaderResourceView* records{};
			ID3D11ShaderResourceView* arguments{};
			std::uint32_t capacity{};
		};
		bool EnsureResources();
		void Reset();
		void QueueShaders(Util::AsyncShaderSet& a_set);
		void ClearShaders();
		[[nodiscard]] bool IsReady() const noexcept override;
		void Consume(const ScreenSpacePhysicalParticles::Core::GPUEventConsumerContext& a_context) override;
		[[nodiscard]] float LingerSeconds() const noexcept override;
		void Draw(ID3D11DeviceContext* a_context, std::uint32_t a_kind);
		/**
		 * @brief A pool's current bindings, empty for an invalid or unallocated pool.
		 * A pool update or resource reset invalidates them.
		 */
		[[nodiscard]] PoolBinding CurrentPool(std::uint32_t a_kind) const noexcept;
		[[nodiscard]] float MemoryMiB() const noexcept;

	private:
		struct Pool
		{
			std::unique_ptr<Buffer> data[2], args[2];
			std::uint32_t capacity{}, front{};
		};
		struct alignas(16) Constants
		{
			float now{}, delta{};
			std::uint32_t water{}, capacity{};
			float solidLifetime{}, waterLifetime{};
			std::uint32_t solidCapacity{}, waterCapacity{};
			float4 rippleMapping{};
		};
		PhysicalSnow& owner;
		Pool pools[2];
		std::unique_ptr<Buffer> workArgs;
		std::unique_ptr<ConstantBuffer> constants, waterInputs;
		winrt::com_ptr<ID3D11ComputeShader> prepareCS, updateCS, transferCS;
		winrt::com_ptr<ID3D11SamplerState> rippleSampler;
		float lastUpdate{}, lastSolidUpdate{};
		ScreenSpacePhysicalParticles::Core::ResidentLifetime solidLifetime, waterLifetime;
		std::array<std::uint32_t, 2> failedRequest{};
		bool allocationFailed{};
	};

	void SetupRuntime();
	void SetupGraphicsResources();
	void EnsureShaders();
	void ConfigureRuntime();
	void ResetClientState() noexcept;
	void StopSnowfall(bool a_drainParticles) noexcept;
	void UpdateEmitter();
	void UpdateWeather();
	void DrawWeatherSettings();
	PhysicalSnowWeather::Properties activeSettings;
	RE::TESWeather* currentWeather{};
	RE::TESWeather* previousWeather{};
	float weatherProgress{ 1.0F };
	bool weatherSnowy{};
	std::atomic_bool suppressNativeSnow{};
	[[nodiscard]] float SnowfallRate() const noexcept;
	void DrawParticles(
		const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context);
	void PreparePointLights(
		const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context);
	[[nodiscard]] bool RendererReady() const noexcept;

	std::atomic_bool diagnosticBurst{};
	std::mutex diagnosticMutex;
	std::optional<RE::NiPoint3> diagnosticOrigin;
	std::atomic_bool resetPending{};
	bool configured{};
	bool setupFailed{};
	bool emitterDirty{ true };
	bool emitterCenterInitialized{};
	float3 emitterCenter{};
	float4 viewSector{ 0.0F, RE::NI_PI, 1.0F, 1.0F };
	std::uint32_t lastWorldspaceKey{};

	ScreenSpacePhysicalParticles::Core::FeatureID ownerFeature{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::EventRouteHandle terminalRoute{};
	ScreenSpacePhysicalParticles::Core::SimulationProfileID flightProfile{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::ParticleTemplateID particleTemplate{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::EmissionProfileID emissionProfile{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::RenderClassID renderClass{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::EmitterHandle emitter{};

	std::unique_ptr<Renderer> renderer;
	std::unique_ptr<TerminalStorage> terminalStorage;
	std::unique_ptr<ConstantBuffer> renderCB;
	Util::AsyncShaderSet shaders;
	winrt::com_ptr<ID3D11VertexShader> vertexShader;
	winrt::com_ptr<ID3D11VertexShader> terminalVertexShader;
	winrt::com_ptr<ID3D11PixelShader> pixelShader;
	winrt::com_ptr<ID3D11Texture2D> flakeTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> flakeTextureSRV;
	winrt::com_ptr<ID3D11SamplerState> flakeSampler;
	winrt::com_ptr<ID3D11SamplerState> lightingSampler;
	winrt::com_ptr<ID3D11BlendState> blendState;
	winrt::com_ptr<ID3D11DepthStencilState> depthState;
	winrt::com_ptr<ID3D11RasterizerState> rasterizerState;
};
