#pragma once

#include "Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.h"
#include "NativeParticleAtlas.h"
#include "NativeParticleCurves.h"
#include "NativeParticleLease.h"
#include "NativeParticleLifetime.h"
#include "Utils/AsyncShaderSet.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace ScreenSpacePhysicalParticles
{
	class NativeParticles final : public Core::INewbornParticleInitializer
	{
	public:
		static NativeParticles& GetSingleton();
		static void InstallHooks();
		static bool HooksInstalled() noexcept;
		void Update(bool running);
		/** @brief True while accepted imports, which the game no longer draws, wait for Update. */
		[[nodiscard]] bool HasPendingImports();
		void DrawSettings();
		json Experiment(const json& request);
#ifdef DEVBENCH_BRIDGE_ENABLED
		void ResetExperiments() { experimentsReset.store(true, std::memory_order_release); }
#endif
		void SetEnabled(bool value)
		{
			enabled.store(value);
			failed.store(false);
			if (!value)
				StopAccepting();
		}
		void StopAccepting() noexcept { accepting.store(false, std::memory_order_release); }
		/** @brief Stops the import after an error until it is toggled again. */
		void Fail() noexcept
		{
			failed.store(true);
			StopAccepting();
		}
		bool Enabled() const { return enabled.load(); }
		/** @brief Queues the shaders on the first call and collects the finished ones after that. */
		void EnsureShaders();
		float LifetimeMultiplier() const { return lifetimeMultiplier.load(std::memory_order_relaxed); }
		void SetLifetimeMultiplier(float value) { lifetimeMultiplier.store(Native::ClampLifetimeMultiplier(value), std::memory_order_relaxed); }
		bool Verbose() const { return verbose.load(std::memory_order_relaxed); }
		void Reset() override;
		void ClearShaderCache() override;
		bool IsReady() const noexcept override;
		void Dispatch(const Core::NewbornInitializationContext& context) override;
		void DiscardRequests() override { ReleaseUpload(); }

	private:
		struct Hooks;
		void Capture(RE::NiParticleSystem* system);
		struct alignas(16) Material
		{
			Native::Color baseColor{ 1, 1, 1, 1 };
			Native::ColorCurve color{};
			std::uint32_t hasColor{}, scaleCount{};
			float alphaThreshold{}, maximumScale{ 1 };
			std::uint32_t atlasCount{ 1 }, sourceOne{};
			std::array<float, Native::kScaleSamples> scale{};
			std::array<float4, Native::kAtlasFrameLimit> atlas{};  // U offset/extent, V offset/extent
			std::uint32_t effectFlags{};
			float softDepth{}, colorScale{ 1 };
			std::uint32_t alphaBlend{};
			Native::AtlasAnimation atlasAnimation{};
			float aspectRatio{ 1 };
			std::uint32_t billboardFlags{};
			float speedAspect{ 1 }, speedStart{};
			float speedEnd{ 1 };
			std::uint32_t clampMode{};
			float lightingInfluence{};
			std::uint32_t padding{};
			float4 falloff{ 0, 1, 1, 1 };
		};
		static_assert(sizeof(Material) == 4800);
		struct alignas(16) Particle
		{
			float4 positionAge{};
			float4 velocityLifetime{};
			float4 appearance{};  // radius, angle at age zero, spin, numeric RGB24
			std::uint32_t atlasAlpha{}, material{};
			std::uint32_t physics{}, renderClass{};
			std::uint32_t atlasState{}, padding[3]{};
		};
		static_assert(sizeof(Particle) == 80);
		class Renderer;
		struct Slot
		{
			Material material{};
			std::string textureName;
			winrt::com_ptr<ID3D11ShaderResourceView> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> palette;
			std::unique_ptr<ConstantBuffer> constants;
			Native::Lease lease;
			std::uint64_t imports{};
			bool occupied{};
			bool ready{};
		};
		struct PhysicsSlot
		{
			Core::SimulationProfileGPU profile{};
			std::size_t hash{};
			Core::SimulationProfileID id{ Core::kInvalidRoute };
			Native::Lease lease;
			bool occupied{}, ready{};
		};

		NativeParticles();
		~NativeParticles();
		bool Describe(RE::NiParticleSystem& system, Material& material, Core::SimulationProfileGPU& physics, ID3D11ShaderResourceView*& texture, ID3D11ShaderResourceView*& palette);
		void SetupGraphics();
		void RegisterSlot(unsigned index);
		void RegisterPhysics(unsigned index);
		void ReleaseUpload();
		void Prepare(const Core::ParticleRenderContext& context);
		void Draw(const Core::ParticleRenderContext& context);

		bool DescribeSystem(RE::NiParticleSystem& system, Material& material);
		bool DescribeMaterial(RE::NiParticleSystem& system, Material& material, ID3D11ShaderResourceView*& texture, ID3D11ShaderResourceView*& palette);
		bool DescribeModifiers(RE::NiParticleSystem& system, Material& material, Core::SimulationProfileGPU& physics);
		bool ValidateDescribedMaterial(RE::NiParticleSystem& system, Material& material);
		struct Prepared
		{
			Particle particle;
			std::uint16_t source;
		};
		bool PrepareCapture(RE::NiParticleSystem& system, bool measuring, Material& material, Core::SimulationProfileGPU& physics, ID3D11ShaderResourceView*& texture, ID3D11ShaderResourceView*& palette, std::vector<Prepared>& prepared);
		void CommitCapture(RE::NiParticleSystem& system, const Material& material, const Core::SimulationProfileGPU& physics, ID3D11ShaderResourceView* texture, ID3D11ShaderResourceView* palette, const std::vector<Prepared>& prepared);
#ifdef DEVBENCH_BRIDGE_ENABLED
		struct ExperimentState;
		void DrainRetiringEffects(ExperimentState& state);
		json ExperimentClear(ExperimentState& state);
		json ExperimentDuration(ExperimentState& state, const json& request);
		json ExperimentMove(ExperimentState& state, const json& request);
		json ExperimentStopEmission(ExperimentState& state, const json& request);
		json ExperimentPlay(ExperimentState& state, const json& request);
		json ExperimentSpawn(ExperimentState& state, const json& request);
		void ExperimentControls(const json& request);
		json BuildExperimentStatus(ExperimentState& state, const json& request);
		void AppendEffectReports(json& result, ExperimentState& experiments, const json& request);
		void AppendCacheReports(json& result, const json& request);
		json ExperimentStatus(ExperimentState& state, const json& request);
#endif

		std::atomic_bool enabled{ false }, accepting{}, failed{}, verbose{};
		std::atomic<float> lifetimeMultiplier{ 1.0F };
		std::atomic_bool measureHook{};
		std::atomic<std::uint64_t> measuredUpdates{}, updateNanoseconds{};
		std::atomic<std::uint64_t> hookCalls{}, hookNanoseconds{}, hookMaximum{}, describedNanoseconds{}, examinedParticles{};
		bool debugQuads{};
#ifdef DEVBENCH_BRIDGE_ENABLED
		std::atomic_bool experimentsReset{};
		std::atomic_uint experimentInboxLimit{ Native::kPendingLimit };
#endif
		std::mutex inboxMutex;
		std::array<Slot, Native::kMaterialLimit> slots;
		std::array<PhysicsSlot, Native::kPhysicsLimit> physicsSlots;
		unsigned materialSpan{}, physicsSpan{};
		std::unordered_multimap<std::size_t, unsigned> physicsLookup;
		std::array<Particle, Native::kPendingLimit> pending{}, upload{};
		unsigned pendingCount{}, uploadCount{};
		bool uploadQueued{};
		double simulationClock{};
		std::uint64_t recycledMaterials{}, recycledPhysics{};
		std::atomic<std::uint64_t> imported{}, rejected{}, inboxWaits{};
		std::atomic<std::uint64_t> materialFull{}, physicsFull{}, inboxFull{};
		Core::FeatureID feature{ Core::kInvalidRoute };
		Core::NewbornInitializerID initializer{ Core::kInvalidRoute };
		Core::ParticleTemplateID particleTemplate{ Core::kInvalidRoute };
		Core::RenderClassID renderClass{ Core::kInvalidRoute };
		std::unique_ptr<Renderer> renderer;
		float cullRadiusScale{ 1 };
		std::unique_ptr<Buffer> materialBins, materialDrawArgs, materialVisibleIDs;
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11ComputeShader> binCountShader, binPrefixShader, binScatterShader;
		std::unique_ptr<Buffer> importBuffer;
		std::unique_ptr<ConstantBuffer> constants;
		winrt::com_ptr<ID3D11ComputeShader> initializeShader;
		winrt::com_ptr<ID3D11VertexShader> vertexShader;
		winrt::com_ptr<ID3D11PixelShader> pixelShader;
		winrt::com_ptr<ID3D11BlendState> blend[4];
		winrt::com_ptr<ID3D11DepthStencilState> depth;
		winrt::com_ptr<ID3D11RasterizerState> rasterizer;
		std::array<winrt::com_ptr<ID3D11SamplerState>, 4> samplers;
	};
}
