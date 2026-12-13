#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.h"

#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <winrt/base.h>

struct PhysicalLeaves final : Feature, ScreenSpacePhysicalParticles::Core::IParticleRuntimeObserver
{
public:
	struct Settings
	{
		float particleSize{ 2.5F };
		float particleLifetime{ 60.0F };
		bool aspenEnabled{ true };
		bool continuousFall{ false };
		bool eventShedding{ true };
		std::uint32_t shedLeavesPerTree{ 120 };
		float shedWindowSeconds{ 0.18F };
		float shedLifetimeSeconds{ 25.0F };
		float leafRangeMeters{ 40.0F };
		std::uint32_t groundLeavesPerTree{ 200 };
		float leavesPerSecond{ 3.0F };
		std::uint32_t maximumLeaves{ 0 };
		std::uint32_t maximumAspens{ 128 };
		float gravity{ 686.0F };
		float dragCoefficient{ 1.1F };
		float massPerArea{ 0.08F };
		float plateResponse{ 1.0F };
		float wakeSpeed{ 20.0F };
		float waterFlowSpeed{ 180.0F };
		float windLift{ 0.35F };
		float bounce{ 0.22F };
		float settleSpeed{ 28.0F };
		float surfaceOffset{ 0.75F };
		float minimumGroundNormalZ{ 0.35F };
		bool proceduralLeafDetail{ true };
		bool debugWhiteQuads{};
	};

	std::string GetName() override { return "Physical Leaves"; }
	std::string GetDisplayName() override { return T("feature.physical_leaves.name", "Physical Leaves"); }
	std::string GetShortName() override { return "PhysicalLeaves"; }
	bool SupportsVR() override { return true; }
	std::string_view GetCategory() const override { return FeatureCategories::kParticles; }
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;

	void SetupResources() override;
	void EarlyPrepass() override;
	void OnStageDrawn(ScreenSpacePhysicalParticles::Core::ParticleRenderStage a_stage) override;
	void OnRuntimeReset() override;
	void ClearShaderCache() override;
	void DrawSettings() override;
	json GetDiagnostics() override;
	/** @brief Registers the devbench command that seeds the debug leaf field. */
	void RegisterUxActions() override;
	void LoadSettings(json& a_json) override;
	void SaveSettings(json& a_json) override;
	void RestoreDefaultSettings() override;
	PhysicalLeaves();
	~PhysicalLeaves();

	void RequestDebugLeafField() noexcept { debugLeafFieldRequested.store(true); }
	/** @brief Queues a wind disturbance for event-driven shedding; callable from any thread. */
	void AddShedDisturbance(const float3& a_origin, float a_strength, float a_maxDistance) noexcept;
	Settings settings{};

private:
	static constexpr float kRetireRangeScale = 1.35F;

	struct alignas(16) RenderCB
	{
		std::uint32_t debugWhiteQuads{};
		std::uint32_t visibleSegmentBase{};
		std::uint32_t particleCapacity{};
		std::uint32_t sceneGammaTarget{};
		std::uint32_t proceduralLeafDetail{};
		float fadeStartDistance{};
		float fadeEndDistance{};
		std::uint32_t drawStage{};
	};
	STATIC_ASSERT_ALIGNAS_16(RenderCB);

	class SharedRenderer;
	class RestingInput;
	class CanopyInitializer;

	void UpdateAspenEmitters();
	bool RefreshAspenEmitters(const std::array<RE::TESObjectCELL*, 9>& a_active, std::size_t a_activeCount);
	std::size_t UpdateAspenEmitterSet(const RE::NiPoint3& a_position, bool a_reselect, double a_nowSeconds);
	void UpdateAspenShedding(const RE::NiPoint3& a_position, std::size_t a_selected, const RE::TESObjectCELL* a_cell, double a_nowSeconds);
	void StopAspenEmitters();
	[[nodiscard]] float LeafRangeUnits() const;
	void InstallWindObserver() noexcept;
	void RemoveWindObserver() noexcept;
	struct AspenEmitter
	{
		RE::ObjectRefHandle reference;
		ScreenSpacePhysicalParticles::Core::EmitterHandle handle;
		ScreenSpacePhysicalParticles::Core::EmitterDesc desc;
		float heightScale{ 1.0F };
		RE::FormID cellID{};
		bool historyPending{ true };
		double lastShedSeconds{ -1.0e9 };
		double shedWindowStartSeconds{ -1.0e9 };
		double shedWindowEndSeconds{ -1.0e9 };
		double shedLastStepSeconds{ -1.0e9 };
		float3 shedAwayDirection{};
		float shedIntensity{ 0.0F };
		float lastShedIntensity{ 0.0F };
		std::uint32_t shedRemainingCount{ 0U };
	};
	bool QueueCanopyHistory(const AspenEmitter& a_tree);
	struct ShedDisturbance
	{
		float3 origin;
		float strength;
		float maxDistance;
		double seconds;
	};
	bool QueueCanopyShower(const AspenEmitter& a_emitter, const float3& a_awayDirection, float a_intensity, std::uint32_t a_count);
	struct AspenCell
	{
		RE::FormID id{};
		bool scanned{};
	};
	std::vector<AspenEmitter> aspenEmitters;
	std::vector<AspenCell> aspenCells;
	std::mutex shedMutex;
	std::vector<ShedDisturbance> pendingSheds;
	float3 lastPlayerPosition{};
	double lastPlayerSampleSeconds{ -1.0 };
	struct GroundCoverRecord
	{
		double seconds{};
		float3 origin{};
	};
	std::unordered_map<RE::FormID, GroundCoverRecord> groundCoverTimes;
	RE::NiPoint3 aspenSelectionPosition{};
	std::uint32_t aspenCell{};
	std::uint64_t canopyHistoryRequested{};
	bool aspenDirty{ true };
	ScreenSpacePhysicalParticles::Core::EmissionProfileID aspenEmissionProfile{ ScreenSpacePhysicalParticles::Core::kInvalidRoute };
	ScreenSpacePhysicalParticles::Core::ParticleTemplateID aspenParticleTemplate{ ScreenSpacePhysicalParticles::Core::kInvalidRoute };
	ScreenSpacePhysicalParticles::Core::ParticleTemplateID canopyHistoryTemplate{ ScreenSpacePhysicalParticles::Core::kInvalidRoute };
	ScreenSpacePhysicalParticles::Core::NewbornInitializerID canopyInitializerID{ ScreenSpacePhysicalParticles::Core::kInvalidRoute };
	[[nodiscard]] std::uint32_t EffectiveMaximumLeaves() const noexcept;
	void SetupSharedRuntime();
	void SetupSharedGraphicsResources();
	void CreateSharedGraphicsResources(ID3D11Device* a_device);
	[[nodiscard]] bool HasSharedResources() const noexcept;
	void ConfigureSharedRuntime();
	void ResetSharedClientState();
	void ResetSharedRuntimeState();
	void EnsureSharedShaders();
	[[nodiscard]] bool QueueDebugLeafField() noexcept;
	[[nodiscard]] bool SharedRendererReady() const noexcept;
	void DrawSharedParticles(
		const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context);
	void DrawSharedParticlesPass(
		const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context,
		bool a_deferredResting);

	std::atomic_bool resetPending{};
	std::uint64_t debugLeafFieldSpawnCount{};
	std::uint32_t debugLeafFieldSequence{};
	std::atomic_bool debugLeafFieldRequested{};
	std::uint32_t lastWorldspaceKey{};
	bool sharedConfigured{};
	bool leavesActive{};
	bool rendererFailed{};

	ScreenSpacePhysicalParticles::Core::FeatureID sharedOwnerFeature{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::PersistentListHandle sharedGroundedList{};
	ScreenSpacePhysicalParticles::Core::SimulationProfileID sharedSimulationProfile{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::ParticleTemplateID sharedParticleTemplate{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::RenderClassID sharedRenderClass{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	std::unique_ptr<SharedRenderer> sharedRenderer;
	std::unique_ptr<RestingInput> restingInput;
	std::unique_ptr<CanopyInitializer> canopyInitializer;
	winrt::com_ptr<ID3D11VertexShader> sharedVertexShader;
	winrt::com_ptr<ID3D11PixelShader> sharedPixelShader;
	winrt::com_ptr<ID3D11PixelShader> sharedRestingPixelShader;

	std::unique_ptr<ConstantBuffer> renderCB;
	winrt::com_ptr<ID3D11ShaderResourceView> leafTextureSRV;
	winrt::com_ptr<ID3D11ShaderResourceView> leafNormalSRV;
	winrt::com_ptr<ID3D11ShaderResourceView> leafRoughnessSRV;
	winrt::com_ptr<ID3D11SamplerState> leafSampler;
	bool leafCompanionsLoaded{};

	winrt::com_ptr<ID3D11BlendState> blendState;
	winrt::com_ptr<ID3D11BlendState> restingBlendState;
	winrt::com_ptr<ID3D11DepthStencilState> depthState;
	winrt::com_ptr<ID3D11RasterizerState> rasterizerState;
	ScreenSpacePhysicalParticles::Core::ParticleRenderContext cachedPreDecalContext{};
	bool hasPreDecalContext{};
};
