#pragma once

#include "../Actors/CoatingChannel.h"
#include "../Utils/WeaponBlade.h"
#include "Buffer.h"
#include "Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.h"
#include "I18n/I18n.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/MathUtils.h"
#include "Utils/PerfUtils.h"
#include "Utils/StagingReadbackRing.h"
#include "WeaponTrailCurve.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>
#include <winrt/base.h>

/** @brief Bounds shared by the Physical Blood settings loader, saver and sliders. */
namespace PhysicalBloodLimits
{
	using Range = Util::Range;
	using IntegerRange = Util::IntegerRange;

	inline constexpr Range kUnitFraction{ 0.0F, 1.0F };
	inline constexpr Range kOpacity{ 0.1F, 1.0F };
	inline constexpr Range kParticleLifetime{ 0.1F, 6.0F };
	inline constexpr Range kParticleSize{ 0.0F, 20.0F };
	inline constexpr Range kInitialSpeed{ 0.0F, 2500.0F };
	inline constexpr Range kAngleDegrees{ -45.0F, 45.0F };
	inline constexpr Range kRibbonBreakTime{ 0.02F, 3.0F };
	inline constexpr Range kWeaponTrailRibbonsPerUnit{ 0.0F, 0.25F };
	inline constexpr Range kGravity{ 200.0F, 1800.0F };
	inline constexpr Range kDrag{ 0.0F, 2.5F };
	inline constexpr Range kVelocityStretch{ 1.0F, 12.0F };
	inline constexpr Range kActorCoatingLifetime{ 0.0F, 3600.0F };
	inline constexpr Range kSplatLifetime{ 1.0F, 60.0F };
	inline constexpr Range kRainWashMultiplier{ 1.0F, 20.0F };
	inline constexpr Range kWaterUpdateRate{ 20.0F, 120.0F };
	inline constexpr Range kWaterFlowSpeed{ 0.0F, 600.0F };
	inline constexpr Range kWaterImpactSizeMultiplier{ 0.5F, 5.0F };
	inline constexpr Range kWaterImpactStrength{ 0.1F, 3.0F };
	inline constexpr Range kWaterMixingTime{ 0.05F, 2.0F };
	inline constexpr Range kWaterDeathDuration{ 0.5F, 60.0F };
	inline constexpr Range kWaterDeathRate{ 0.0F, 100.0F };
	inline constexpr Range kWaterDeathSpread{ 0.1F, 100.0F };
	inline constexpr Range kWeaponTrailDropletsPerUnit{ 0.0F, 5.0F };
	inline constexpr Range kWeaponTrailLength{ 0.0F, 180.0F };
	inline constexpr Range kWeaponTrailDuration{ 0.1F, 1.5F };
	inline constexpr Range kWeaponTrailVelocityInheritance{ 0.0F, 0.3F };
	inline constexpr Range kWeaponTrailBladeBias{ -1.0F, 1.0F };
	inline constexpr IntegerRange kParticlesPerHit{ 0, 256 };
	inline constexpr IntegerRange kRibbonsPerHit{ 0, 32 };
}

// Gameplay hooks read immutable profiles and enqueue bursts while the render thread owns GPU work;
// resources rebuild behind closed burst publication so callback addresses stay valid.
struct PhysicalBlood final :
    Feature,
    ScreenSpacePhysicalParticles::Core::IParticleRuntimeObserver,
    ScreenSpacePhysicalParticles::ICoatingChannelProvider
{
public:
	static constexpr std::size_t kMaxBloodMeshProfiles = 64;
	static constexpr std::uint32_t kWaterFieldSize = 1024;
	static constexpr float kWaterFieldExtent = 8192.0F;
	static constexpr std::size_t kWaterActivityReadbackCount = 3;
	// Must match the t96/t97 registers in WaterBlood.hlsli.
	static constexpr std::uint32_t kWaterResourceSlot = 96;
	static constexpr std::int32_t kMinimumOwnedSplatCapacity = 4096;
	static constexpr std::int32_t kDefaultOwnedSplatCapacity = 131072;
	static constexpr std::int32_t kMaximumOwnedSplatCapacity = 524288;
	static constexpr std::uint32_t kOwnedSplatStateWords = 6;
	static constexpr std::size_t kMaxRecentDeaths = 32;
	static constexpr std::size_t kTrailHandCount = 2;
	static constexpr std::size_t kMaxActiveWeaponTrails = 64;
	static constexpr std::size_t kPendingTrailRequestCapacity = 128;
	static constexpr std::uint32_t kMaximumDiagnosticBurst = 4096;
	// Must match PhysicalBloodWeaponEmitterNewbornCS.hlsl.
	static constexpr std::uint32_t kRibbonPayload = 0x40000000U;  ///< Payload flag of a request for ribbons
	static constexpr std::uint32_t kRibbonPoints = 8;             ///< Particles joined into one ribbon
	static constexpr float kMaximumSimulationStepSeconds = 1.0F / 20.0F;

	virtual std::string GetName() override { return "Physical Blood"; }
	virtual std::string GetDisplayName() override { return T("feature.physical_blood.name", "Physical Blood"); }
	virtual std::string GetShortName() override { return "PhysicalBlood"; }
	virtual bool SupportsVR() override { return true; }
	virtual std::string_view GetShaderDefineName() override { return "PHYSICAL_BLOOD"; }
	virtual bool HasShaderDefine(RE::BSShader::Type a_type) override { return loaded && a_type == RE::BSShader::Type::Water; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kParticles; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.physical_blood.description", "Adds GPU-simulated blood sprays with ballistic motion and temporary ground splats."),
			{ T("feature.physical_blood.key_feature_1", "Hit-vector-aligned angular sprays"),
				T("feature.physical_blood.key_feature_2", "Compute-shader gravity and drag"),
				T("feature.physical_blood.key_feature_3", "Velocity-stretched blood droplets"),
				T("feature.physical_blood.key_feature_4", "Depth-tested temporary ground splats") }
		};
	}

	enum class DistributionMode : std::uint32_t
	{
		kUniform = 0U,
		kNormal = 1U,
		kBiasLow = 2U,
		kBiasHigh = 3U
	};

	struct DistributionRange
	{
		float minimum{};
		float maximum{ 1.0F };
		DistributionMode distribution{ DistributionMode::kUniform };
		bool operator==(const DistributionRange&) const = default;
	};

	struct EmissionSettings
	{
		int particlesPerHit{ 72 };
		int ribbonsPerHit{ 4 };
		DistributionRange initialSpeed{ 360.0F, 1040.0F, DistributionMode::kBiasLow };
		DistributionRange horizontalAngleDegrees{ -15.0F, 15.0F, DistributionMode::kNormal };
		DistributionRange verticalAngleDegrees{ -12.0F, 12.0F, DistributionMode::kNormal };
		DistributionRange particleLifetime{ 1.12F, 2.16F, DistributionMode::kNormal };
		DistributionRange particleSize{ 1.3F, 4.0F, DistributionMode::kBiasLow };
		bool operator==(const EmissionSettings&) const = default;
	};

	struct Settings
	{
		std::uint32_t maximumParticles{};
		bool enabled{ true };
		bool hijackBloodMeshes{ true };
		bool suppressBodyDecals{ true };
		bool suppressMeshDecals{ true };
		float reverseSprayFraction{ .35F };
		DistributionRange ribbonLifetime{ .8F, 1.4F, DistributionMode::kNormal };
		float ribbonBreakTime{ .22F };
		float weaponTrailRibbonsPerUnit{ .0125F };
		EmissionSettings defaultEmission{};
		float gravity{ 980.0F };
		float drag{ 0.55F };
		float velocityStretch{ 1.0F };
		float splatLifetime{ 14.0F };
		float actorCoatingLifetime{ 120.0F };
		float rainWashMultiplier{ 6.0F };
		float opacity{ 0.88F };
		std::int32_t maximumSplats{ kDefaultOwnedSplatCapacity };
		float waterUpdateRate{ 30.0F };
		float waterFlowSpeed{ 180.0F };
		float waterDiffusion{ 0.12F };
		float waterDissipation{ 0.08F };
		float waterImpactSizeMultiplier{ 1.0F };
		float waterImpactStrength{ 1.0F };
		float waterOpacity{ 0.82F };
		float waterMixingTime{ 0.45F };
		bool waterDeathEnabled{ true };
		float waterDeathDuration{ 8.0F };
		float waterDeathRate{ 20.0F };
		float waterDeathSpread{ 12.0F };
		bool weaponTrailsEnabled{ true };
		DistributionRange weaponTrailParticleLifetime{
			1.12F, 2.16F, DistributionMode::kNormal
		};
		DistributionRange weaponTrailParticleSize{
			1.3F, 4.0F, DistributionMode::kBiasLow
		};
		float weaponTrailDropletsPerUnit{ 0.2F };
		float weaponTrailLength{ 80.0F };
		float weaponTrailDuration{ 0.42F };
		float weaponTrailVelocityInheritance{ 0.10F };
		float weaponTrailBladeBias{ 0.45F };
	};

	PhysicalBlood();
	~PhysicalBlood();

	Settings settings{};

	// Throws if a required resource cannot be created.
	virtual void SetupResources() override;

	// Marks the feature unavailable when SSPP is not loaded.
	virtual void PostPostLoad() override;

	// Requests render-thread cleanup after an SSPP runtime reset.
	void OnRuntimeReset() override;
	void OnStageDrawn(ScreenSpacePhysicalParticles::Core::ParticleRenderStage a_stage) override;
	bool HasIdleWork(ScreenSpacePhysicalParticles::Core::ParticleRenderStage a_stage) const override;

	virtual void EarlyPrepass() override;

	/// Binds the water dye resources for the current water draw, remembering what t66/t67 held.
	void BindWaterShaderResources();
	void RestoreWaterShaderResources();
	ScreenSpacePhysicalParticles::CoatingChannelState CoatingState() const noexcept override;
	bool BindCoatingWashWater(float4& mapping) override;
	void DumpCoatingDiagnostics(const std::filesystem::path& directory) override;

	virtual void ClearShaderCache() override;

	virtual void DrawSettings() override;
	/** @brief Registers the devbench diagnostic burst, NIF, trail and decal-status actions. */
	void RegisterUxActions() override;

	virtual void LoadSettings(json& a_json) override;

	virtual void SaveSettings(json& a_json) override;

	virtual void RestoreDefaultSettings() override;

	bool IsEnabled() const noexcept;
	// Call on the main thread; uses the default emission profile.
	bool EmitDiagnosticNif();
	bool EmitDiagnosticBurst(std::uint32_t a_count = 256, bool a_towardPlayer = false, const RE::NiPoint3* a_origin = nullptr, const RE::NiPoint3* a_direction = nullptr);
	void RequestDiagnosticTrail() { diagnosticTrail.store(true); }
	std::atomic<std::uint64_t> suppressedBloodDecals{};

private:
	/// Updates water dye inside SSPP's isolated main-view post-composite context.
	void UpdateWaterPostComposite();
	/// True when blood reached water since the epoch last seen, or a death still has dye to add.
	bool HasNewWaterProducer(std::uint64_t a_epoch) const;
	/// True when the camera has left the middle of an empty water field.
	bool WaterRecenterDue() const;

	class SharedRenderer;
	class SharedTerminalEventConsumer;
	class SharedTrailNewbornInitializer;
	class WaterDeathObserver;

	enum class NifMatchMode : std::uint8_t
	{
		kFilename,
		kExactPath
	};

	struct BloodMeshProfile
	{
		std::string modelPath;
		NifMatchMode matchMode{ NifMatchMode::kFilename };
		bool enabled{ true };
		bool suppressOriginal{ true };
		EmissionSettings emission{};
		bool operator==(const BloodMeshProfile&) const = default;
	};
	using BloodMeshProfileList = std::vector<BloodMeshProfile>;

	void DrawNifHijackingPage();
	void DrawNifProfileList(BloodMeshProfileList& profiles, std::size_t& selectedIndex, bool& hijackingEnabled);
	void DrawNifProfileDetails(BloodMeshProfileList& profiles, std::size_t& selectedIndex);
	void DrawBloodTrailsPage();
	void DrawAppearancePhysicsPage();
	void DrawWaterDispersionPage();
	void DrawWaterDeathPage();
	void DrawDiagnosticsPage();

	struct alignas(16) OwnedSplatGPU
	{
		float3 position{};
		float spawnTime{};

		float3 tangent{ 1.0F, 0.0F, 0.0F };
		float radius{};

		float3 bitangent{ 0.0F, 1.0F, 0.0F };
		float longitudinalExtent{ 1.0F };

		float opacity{ 1.0F };
		float rainAgeAtSpawn{};
		float variation{};
		std::uint32_t serial{};
	};
	STATIC_ASSERT_ALIGNAS_16(OwnedSplatGPU);
	static_assert(sizeof(OwnedSplatGPU) == 64);

	struct alignas(16) WaterFieldCB
	{
		float2 center{};
		float2 previousCenter{};
		float extent{ kWaterFieldExtent };
		float flowStep{};
		float diffusionBlend{};
		float decayMultiplier{ 1.0F };
		float coreReleaseFraction{};
		float flowOffsetX{};
		float flowOffsetY{};
		float flowWidth{};
		float flowHeight{};
		std::uint32_t densityActive{};
		float2 inverseDimensions{};
		float waterOpacity{ 0.82F };
		float waterReserved{};
		float flowDisplacementBound{};
		float rippleDelta{};
		float4 rippleMapping{};
		float4 rippleWaterMapping{};
	};
	STATIC_ASSERT_ALIGNAS_16(WaterFieldCB);
	static_assert(sizeof(WaterFieldCB) == 112);

	struct alignas(16) SharedRenderCB
	{
		std::uint32_t visibleSegmentBase{};
		std::uint32_t particleCapacity{};
		std::uint32_t renderClass{};
		std::uint32_t ownedSplatCapacity{};

		float currentTime{};
		float splatLifetime{};
		std::uint32_t ownedSplatSegment{};
		float deltaTime{};
		float rainAge{};
		std::uint32_t airborneRenderClass{};
		float2 rainPadding{};
		float velocityStretch{ 1.0F };
		std::uint32_t sceneGammaTarget{};
		float2 padding{};
	};
	STATIC_ASSERT_ALIGNAS_16(SharedRenderCB);
	static_assert(sizeof(SharedRenderCB) == 64);

	struct OwnedSplatArguments
	{
		D3D11_DRAW_INSTANCED_INDIRECT_ARGS draws[2]{ { 14U, 0U, 0U, 0U }, { 14U, 0U, 0U, 0U } };
	};
	static_assert(sizeof(OwnedSplatArguments) == 32);

	struct alignas(16) TerminalEventCB
	{
		float2 center{};
		float extent{ kWaterFieldExtent };
		float impactSizeMultiplier{ 1.0F };

		float impactStrength{ 1.0F };
		float currentTime{};
		float rainAge{};
		std::uint32_t splatCapacity{ kDefaultOwnedSplatCapacity };
		float4 rainCapture{};
	};
	STATIC_ASSERT_ALIGNAS_16(TerminalEventCB);
	static_assert(sizeof(TerminalEventCB) == 48);

	using ResolvedBlade = ScreenSpacePhysicalParticles::WeaponBladeSegment;

	struct PendingTrailRequest
	{
		RE::ActorHandle actor{};
		std::uint32_t weaponFormID{};
		std::uint32_t epoch{};
		std::uint8_t handIndex{};
		bool activate{};
		ScreenSpacePhysicalParticles::AttackTrailSource source{};
		double timeSeconds{};
	};

	struct PendingTrailRequestSlot
	{
		std::atomic<std::uint32_t> state{};
		PendingTrailRequest request{};
	};

	struct TrailCurveGPU
	{
		std::array<float4, 4> base{}, tip{};
		float4 timing{};              // clipped u start/end, segment duration, current age of B
		std::array<float, 36> arc{};  // 33 cumulative tip arc lengths, padded
		std::array<std::uint32_t, 4> identity{};
	};
	static_assert(sizeof(TrailCurveGPU) == 304);
	struct ActiveWeaponTrail : ScreenSpacePhysicalParticles::WeaponBladeCache
	{
		RE::ActorHandle actor{};
		BloodTrail::History<RE::NiPoint3> history;
		std::uint32_t weaponFormID{};
		std::uint8_t handIndex{};
		bool emitting{};
		double hitTime{}, endTime{};
		float emissionPhase{};
		float ribbonPhase{};
		std::vector<std::pair<TrailCurveGPU, double>> pendingCurves;
		float pendingDuration{};
		ScreenSpacePhysicalParticles::AttackTrailSource source{};
	};

	struct RecentDeath
	{
		RE::ActorHandle actor{};
		double expiresAt{};
		double sampledAt{};
		float pendingMass{};
	};
	struct WaterDeathRequest
	{
		RE::RefHandle actor{};
		std::uint32_t epoch{};
	};
	static_assert(std::atomic<WaterDeathRequest>::is_always_lock_free);
	struct alignas(16) WaterDeathPaintCB
	{
		float2 center{};
		float extent{ kWaterFieldExtent };
		float impactSizeMultiplier{ 1.0F };
		float impactStrength{ 1.0F };
		std::uint32_t count{};
		float2 pad{};
		std::array<float4, kMaxRecentDeaths> paints{};
	};
	static_assert(sizeof(WaterDeathPaintCB) == 544);

	struct alignas(16) TrailNewbornCB
	{
		std::uint32_t expectedInitializer{
			ScreenSpacePhysicalParticles::Core::kInvalidRoute
		};
		float velocityInheritance{};
		float bladeBias{};
		float ribbonBreakTime{};
		ScreenSpacePhysicalParticles::Core::ScalarDistributionGPU ribbonLifetime{};
	};
	STATIC_ASSERT_ALIGNAS_16(TrailNewbornCB);
	static_assert(sizeof(TrailNewbornCB) == 32);

	struct TrailDiagnostics
	{
		std::uint32_t activeTrails{};
		std::uint32_t queuedSegments{};
		std::uint32_t droppedActivations{};
	};

	// Hook threads read immutable profiles while the UI atomically publishes replacements.
	std::atomic<std::shared_ptr<const BloodMeshProfileList>> bloodMeshProfiles{
		std::make_shared<const BloodMeshProfileList>()
	};
	std::size_t selectedBloodMeshProfileIndex{};
	std::size_t selectedEmissionDistributionIndex{};
	std::size_t selectedTrailEmissionDistributionIndex{};
	std::int32_t maximumSplatsDraft{ kDefaultOwnedSplatCapacity };
	std::string pendingBloodMeshPath;
	std::string bloodMeshProfileMessage;
	bool addingBloodMeshProfile{};
	bool bloodMeshProfileMessageIsError{};
	std::atomic_bool hookFeatureEnabled{ true };
	std::atomic_bool texturesLoaded{};
	std::atomic_bool textureReloadRequested{};
	std::atomic_bool hookNifHijackingEnabled{ true };
	std::atomic_bool hookSuppressBodyDecals{ true };
	std::atomic_bool hookSuppressMeshDecals{ true };
	std::atomic<float> hookReverseSprayFraction{ .35F };
	std::atomic_bool hookWeaponTrailsEnabled{ true };
	std::atomic_bool hookWaterDeathEnabled{ true };
	std::atomic<float> hookOpacity{ 0.88F };
	std::atomic_bool runtimeResetPending{};
	std::array<PendingTrailRequestSlot, kPendingTrailRequestCapacity>
		pendingTrailRequests{};
	std::atomic<std::uint32_t> pendingTrailWriteCursor{};
	std::atomic<std::uint32_t> trailActivationEpoch{ 1U };
	std::atomic<std::uint32_t> droppedTrailActivations{};
	double trailTime{};
	double trailSampleWallSeconds{}, trailPreviousWallSeconds{};
	float trailFrameDelta{};
	static constexpr std::size_t kTrailCurveCapacity = kMaxActiveWeaponTrails * 4;
	static_assert(kTrailCurveCapacity == 256);  // Matches the newborn shader lookup.
	std::array<TrailCurveGPU, kTrailCurveCapacity> trailCurves{};
	std::array<double, kTrailCurveCapacity> trailCurveTimes{};
	std::uint32_t trailCurveSerial{};
	std::atomic_bool diagnosticTrail{};
	std::unique_ptr<Buffer> trailCurveBuffer;
	// A matching zero readback may retire density; newer bursts invalidate it.
	std::atomic<std::uint64_t> waterActivityEpoch{};
	std::atomic<std::uint32_t> nextSeed{ 0xB100D123U };
	bool shaderFailureLogged{};
	bool trailShaderCompileFailed{};
	bool weaponTrailsEnabledLastFrame{ true };
	bool runtimeEnabledLastFrame{ true };
	float2 waterFieldCenter{};
	float waterUpdateAccumulator{};
	std::uint64_t observedWaterActivityEpoch{};
	bool waterFieldCenterInitialized{};
	bool waterDensityActive{};
	bool coatingWashBound{};
	std::uint32_t waterActiveTiles{};
	std::array<ActiveWeaponTrail, kMaxActiveWeaponTrails> activeWeaponTrails{};
	TrailDiagnostics trailDiagnostics{};
	std::array<std::atomic<WaterDeathRequest>, kMaxRecentDeaths> pendingWaterDeaths{};
	std::atomic<std::uint32_t> waterDeathEpoch{ 1U };
	std::array<RecentDeath, kMaxRecentDeaths> recentDeaths{};
	double waterDeathTime{};
	double nextWaterDeathPoll{};
	bool waterDeathEnabledLastFrame{ true };
	std::unique_ptr<ConstantBuffer> waterDeathPaintCB;
	winrt::com_ptr<ID3D11ComputeShader> waterDeathPaintCS;
	double splatRainAge{};

	std::unique_ptr<ConstantBuffer> waterFieldCB;
	std::unique_ptr<ConstantBuffer> sharedRenderCB;
	std::unique_ptr<ConstantBuffer> terminalEventCB;
	std::unique_ptr<Buffer> ownedSplats;
	std::unique_ptr<Buffer> ownedSplatState;
	winrt::com_ptr<ID3D11UnorderedAccessView> ownedSplatFrameCounterUAV;
	std::unique_ptr<Buffer> ownedSplatDrawArguments;
	std::uint32_t allocatedOwnedSplatCapacity{};
	std::unique_ptr<SharedRenderer> sharedSplatRenderer;
	std::unique_ptr<SharedRenderer> sharedAirborneRenderer;
	std::unique_ptr<SharedTerminalEventConsumer> sharedTerminalEventConsumer;
	std::unique_ptr<SharedTrailNewbornInitializer> sharedTrailNewbornInitializer;
	ScreenSpacePhysicalParticles::Core::EventRouteHandle sharedTerminalEventRoute{};
	ScreenSpacePhysicalParticles::Core::SimulationProfileID sharedFlyingProfile{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::ParticleTemplateID sharedFlyingTemplate{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::NewbornInitializerID sharedTrailNewbornInitializerID{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::ParticleTemplateID sharedTrailFlyingTemplate{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::RenderClassID sharedSplatRenderClass{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	ScreenSpacePhysicalParticles::Core::RenderClassID sharedAirborneRenderClass{
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	std::uint32_t sharedOwnerFeature{ ScreenSpacePhysicalParticles::Core::kInvalidRoute };
	// Atomic owner/template pair published only after registration completes.
	std::atomic<std::uint64_t> sharedBurstRouting{
		(static_cast<std::uint64_t>(ScreenSpacePhysicalParticles::Core::kInvalidRoute) << 32U) |
		ScreenSpacePhysicalParticles::Core::kInvalidRoute
	};
	std::atomic_bool sharedEmissionReady{};
	bool sharedRegistrationReady{};
	float sharedConfiguredGravity{};
	float sharedConfiguredDrag{};
	bool sharedConfiguredEnabled{};
	bool trailRegistrationFailureLogged{};

	struct SceneCopyTarget
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		DXGI_FORMAT sourceFormat{ DXGI_FORMAT_UNKNOWN };
		std::uint32_t width{};
		std::uint32_t height{};
	};
	static bool EnsureSceneTextureCopy(
		ID3D11Device* a_device,
		ID3D11Texture2D* a_source,
		SceneCopyTarget& a_target,
		const char* a_name,
		bool a_depthCopy);

	winrt::com_ptr<ID3D11BlendState> blendState;
	winrt::com_ptr<ID3D11BlendState> splatBlendState;
	winrt::com_ptr<ID3D11DepthStencilState> depthState;
	winrt::com_ptr<ID3D11DepthStencilState> splatDepthState;
	winrt::com_ptr<ID3D11RasterizerState> rasterizerState;
	winrt::com_ptr<ID3D11RasterizerState> splatRasterizerState;
	SceneCopyTarget splatDepthCopy;
	SceneCopyTarget splatNormalRoughnessCopy;
	winrt::com_ptr<ID3D11SamplerState> bloodAtlasSampler;
	winrt::com_ptr<ID3D11Texture2D> bloodDiffuseTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> bloodDiffuseSRV;
	winrt::com_ptr<ID3D11Texture2D> bloodNormalTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> bloodNormalSRV;
	std::array<winrt::com_ptr<ID3D11Texture2D>, 2> waterDensityTexture;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 2> waterDensitySRV;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 2> waterDensityUAV;
	std::array<winrt::com_ptr<ID3D11Texture2D>, 2> waterTileTexture;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 2> waterTileSRV;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 2> waterTileUAV;
	std::unique_ptr<StructuredBuffer> waterActiveTileList;
	std::unique_ptr<Buffer> waterDispatchArguments;
	winrt::com_ptr<ID3D11Texture2D> waterMixedSourceTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> waterMixedSourceSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> waterMixedSourceUAV;
	winrt::com_ptr<ID3D11Texture2D> waterCoherentSourceTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> waterCoherentSourceSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> waterCoherentSourceUAV;
	winrt::com_ptr<ID3D11Texture1D> waterActivityTexture;
	winrt::com_ptr<ID3D11UnorderedAccessView> waterActivityUAV;
	Util::StagingReadbackRing<ID3D11Texture1D, kWaterActivityReadbackCount, std::uint64_t> waterActivityReadback;
	Util::AsyncShaderSet shaders;
	Util::AsyncShaderSet trailShaders;
	winrt::com_ptr<ID3D11ComputeShader> waterAdvectCS;
	winrt::com_ptr<ID3D11ComputeShader> waterCompactAdvectCS;
	winrt::com_ptr<ID3D11ComputeShader> waterPlanCS;
	winrt::com_ptr<ID3D11ComputeShader> ownedSplatDrawArgsCS;
	winrt::com_ptr<ID3D11ComputeShader> sharedTerminalEventCS;
	winrt::com_ptr<ID3D11VertexShader> sharedAirborneVS;
	winrt::com_ptr<ID3D11VertexShader> ribbonVS;
	winrt::com_ptr<ID3D11PixelShader> ribbonPS;
	winrt::com_ptr<ID3D11Texture2D> ribbonTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> ribbonTextureSRV;
	winrt::com_ptr<ID3D11PixelShader> sharedAirbornePS;
	winrt::com_ptr<ID3D11VertexShader> sharedSplatVS;
	winrt::com_ptr<ID3D11PixelShader> sharedSplatPS;
	std::unique_ptr<ConstantBuffer> trailNewbornCB;
	winrt::com_ptr<ID3D11ComputeShader> trailNewbornCS;
	winrt::com_ptr<ID3D11SamplerState> waterLinearSampler;
	// Pixel slots t66/t67 belong to Physical Sky outside water draws.
	winrt::com_ptr<ID3D11ShaderResourceView> savedWaterSlots[2];
	bool waterSlotsSaved{};
	std::uint32_t currentWaterDensity{};

	struct ActorProcessHitHook
	{
		static void thunk(RE::Actor* a_target, RE::HitData& a_hitData);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct WaterRestoreGeometryHook
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct BloodDecalHook
	{
		static void thunk(RE::BGSDecalManager* manager, RE::DECAL_CREATION_DATA& data, bool force, void* context);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CharacterAnimationUpdateHook
	{
		static void thunk(RE::Character* a_actor, RE::BSAnimationUpdateData& a_data);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct PlayerAnimationUpdateHook
	{
		static void thunk(
			RE::PlayerCharacter* a_actor,
			RE::BSAnimationUpdateData& a_data);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct HitBloodSpawnHook
	{
		static RE::BSTempEffectParticle* thunk(
			RE::TESObjectCELL* cell, float lifetime, const char* model,
			RE::NiPoint3& direction, RE::NiPoint3& position, float scale,
			std::uint32_t flags, RE::NiAVObject* target);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct ParticleEffectSpawnHook
	{
		static RE::BSTempEffectParticle* thunk(
			RE::TESObjectCELL* a_cell,
			float a_lifetime,
			const char* a_modelName,
			const RE::NiMatrix3& a_rotation,
			const RE::NiPoint3& a_position,
			float a_scale,
			std::uint32_t a_flags,
			RE::NiAVObject* a_target);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void UpdateWaterField(float a_deltaTime);
	void UpdateSplatWeather(float a_deltaTime);
	void InstallWaterDeathObserver();
	void UpdateWaterDeaths(float a_deltaTime);
	void ResetWaterDeaths();
	void PaintWaterDeaths();
	void PollWaterActivityReadbacks();
	void QueueWaterActivityReadback(std::uint64_t a_epoch);
	void SetWaterDensityActive(bool a_active);
	void EnsureShaders();
	void PrepareFrame();
	void PublishHookSettings();
	void SetupSharedResources();
	void RecreateOwnedSplatResources(std::uint32_t a_capacity);
	void QueueSharedShaders(Util::AsyncShaderSet& a_set);
	void RegisterSharedRuntime();
	void RefreshSharedRuntimeConfiguration();
	[[nodiscard]] bool ConfigureSharedSimulation();
	[[nodiscard]] bool ConfigureTrailRuntime();
	[[nodiscard]] ScreenSpacePhysicalParticles::Core::BurstRequestGPU BuildTrailBurst() const;
	void InitializeWaterFieldCenter();
	[[nodiscard]] bool QueueSharedBurst(
		const RE::NiPoint3& a_origin,
		const RE::NiPoint3& a_direction,
		std::uint32_t a_seed,
		std::uint32_t a_payloadID,
		const EmissionSettings& a_emission);
	[[nodiscard]] bool SharedRendererReady(bool a_splat) const noexcept;
	void PrepareSharedRenderer(
		bool a_splat,
		const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context);
	void DrawSharedRenderer(
		bool a_splat,
		const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context);
	[[nodiscard]] bool SharedTerminalEventConsumerReady() const noexcept;
	void ConsumeSharedTerminalEvents(
		const ScreenSpacePhysicalParticles::Core::GPUEventConsumerContext& a_context);
	void SetupTrailResources();
	void CreatePipelineStates(ID3D11Device* device);
	void LoadBloodTextures(ID3D11Device* device);
	void CreateWaterFieldResources(ID3D11Device* device);
	void UpdateWeaponTrails(float a_deltaTime);
	void ResetWeaponTrails();
	[[nodiscard]] bool ResolveBladeEndpoints(
		RE::Actor& a_actor,
		std::size_t a_handIndex,
		std::uint32_t a_weaponFormID,
		ActiveWeaponTrail& a_trail,
		ResolvedBlade& a_result) const;
	[[nodiscard]] bool QueueWeaponTrailActivation(
		RE::Actor& a_actor,
		std::uint32_t a_weaponFormID,
		std::size_t a_handIndex,
		const ScreenSpacePhysicalParticles::AttackTrailSource& a_source = {}) noexcept;
	[[nodiscard]] bool QueueWeaponTrailRequest(
		RE::Actor& a_actor,
		std::uint32_t a_weaponFormID,
		std::size_t a_handIndex,
		bool a_activate,
		const ScreenSpacePhysicalParticles::AttackTrailSource& a_source = {}) noexcept;
	void InstallPrecisionTrailObserver();
	void ObservePrecisionHit(RE::Actor* a_attacker, RE::TESObjectREFR* a_target,
		RE::hkpRigidBody* a_attackBody, const RE::HitData& a_hit);
	void ApplyWeaponTrailRequest(const PendingTrailRequest& a_request);
	void ReleaseWeaponTrail(ActiveWeaponTrail& a_trail) noexcept;
	void EmitTrailSegment(ActiveWeaponTrail& a_trail, std::size_t a_segment);
	void FlushTrailEmission(ActiveWeaponTrail& a_trail);
	void ObserveActorUpdate(RE::Actor* a_actor) noexcept;
	void EnsureTrailShaders();
	void RefreshWeaponTrailActivationGate() noexcept;
	[[nodiscard]] bool TrailNewbornReady() const noexcept;
	void DispatchTrailNewborn(
		const ScreenSpacePhysicalParticles::Core::NewbornInitializationContext& a_context);
	[[nodiscard]] bool HandleResolvedHit(
		const RE::HitData& a_hitData,
		RE::Actor* a_aggressor,
		RE::Actor* a_target);
	[[nodiscard]] static bool TargetBleeds(const RE::Actor* a_target) noexcept;
	void ResetRuntimeState();
	[[nodiscard]] bool HandleEffectSpawn(
		const RE::NiPoint3& a_position,
		const RE::NiPoint3& a_direction,
		std::string_view a_modelName);
	void ResetBloodMeshProfiles(const EmissionSettings& a_emission);
	[[nodiscard]] std::shared_ptr<const BloodMeshProfileList> LoadBloodMeshProfiles() const noexcept;
	void PublishBloodMeshProfiles(BloodMeshProfileList a_profiles);
	[[nodiscard]] static bool IsValidNifPath(std::string_view a_normalizedPath);
	[[nodiscard]] static EmissionSettings LoadEmissionSettings(const json& a_json, const EmissionSettings& a_defaults);
	static void SaveEmissionSettings(json& a_json, const EmissionSettings& a_emission);
	[[nodiscard]] static ScreenSpacePhysicalParticles::Core::ScalarDistributionGPU MakeSharedDistribution(
		const DistributionRange& a_range);

	[[nodiscard]] static RE::NiPoint3 NormalizeDirection(const RE::NiPoint3& a_value) noexcept;
	std::uint32_t NextRandom() noexcept;
};
