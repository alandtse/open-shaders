#include "ScreenSpacePhysicalParticles.h"
#include "Features/SnowTransport.h"
#include "GpuPass.h"
#include "Menu.h"
#include "Utils/ComponentTimers.h"
#include "Utils/IsolatedContextState.h"
#include "Utils/MathUtils.h"
#include "Utils/ParticleCapacity.h"
#include "Utils/SceneKey.h"

#include "Features/ScreenSpacePhysicalParticles/Actors/ActorCoatings.h"
#include "Features/ScreenSpacePhysicalParticles/Collision/ActorCollisionProvider.h"
#include "Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.h"
#include "Features/ScreenSpacePhysicalParticles/Fields/EnvironmentalFields.h"
#include "Features/ScreenSpacePhysicalParticles/Fields/ParticleWind.h"
#include "Features/ScreenSpacePhysicalParticles/Flames/FlameCards.h"
#include "Features/ScreenSpacePhysicalParticles/NativeParticles/NativeParticles.h"
#include "Features/ScreenSpacePhysicalParticles/OrthographicHeightField.h"
#include "Features/ScreenSpacePhysicalParticles/ParticlePointLights.h"
#include "Features/ScreenSpacePhysicalParticles/RadialDepthCubemap.h"
#include "Features/ScreenSpacePhysicalParticles/SmokeVolume/SmokeVolume.h"
#include "Features/ScreenSpacePhysicalParticles/StressTest.h"
#include "Globals.h"
#include "Profiler.h"
#include "Utils/ParticleStateBackup.h"
#include "Utils/UI.h"

#include "Utils/SettingsUI.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <d3d11_1.h>
#include <format>
#include <memory>
#include <optional>
#include <string_view>

namespace UI = ScreenSpacePhysicalParticles::SettingsUI;

namespace
{
	// Bridges short gaps between bursts so the captures and wind field are not rebuilt for each one.
	constexpr double kIdleGraceSeconds = 2.0;
	constexpr std::string_view kUnavailableValue = "--";
	constexpr ImU32 kMarkerOutlineColor = IM_COL32(0, 0, 0, 230);
	constexpr ImU32 kMarkerAccentColor = IM_COL32(255, 220, 32, 255);
	constexpr ImU32 kFaceLabelShadowColor = IM_COL32(0, 0, 0, 255);
	constexpr ImU32 kFaceLabelColor = IM_COL32(255, 220, 90, 255);

	const Util::IsolatedContextState& GetIsolatedContextState(ID3D11DeviceContext* a_context)
	{
		static Util::IsolatedContextState state;
		static ID3D11Device* initializedDevice{};
		static ID3D11DeviceContext* initializedContext{};
		if (initializedDevice == globals::d3d::device && initializedContext == a_context)
			return state;
		initializedDevice = globals::d3d::device;
		initializedContext = a_context;
		winrt::com_ptr<ID3D11Device1> device1;
		winrt::com_ptr<ID3D11DeviceContext1> context1;
		if (initializedDevice && a_context &&
			SUCCEEDED(initializedDevice->QueryInterface(IID_PPV_ARGS(device1.put()))) &&
			SUCCEEDED(a_context->QueryInterface(IID_PPV_ARGS(context1.put()))))
			state.Initialize(device1.get(), context1.get(), "SSPP::ContextState");
		else
			state.Reset();
		return state;
	}

	/** @brief True while draws outside the particle runtime need the post-world stage and its camera. */
	bool HasOverlayWork()
	{
		return ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().HasWork() ||
		       ScreenSpacePhysicalParticles::FlameCards::GetSingleton().HasWork();
	}

	class ScopedParticleContextState
	{
	public:
		explicit ScopedParticleContextState(ID3D11DeviceContext* a_context, bool a_rendering = false) :
			rendering(a_rendering)
		{
			std::optional<ScopedGpuPass> profile;
			if (globals::features::screenSpacePhysicalParticles.settings.detailedProfiling)
				profile.emplace(rendering ? "SSPP::Rendering::StateIsolation" : "SSPP::StateIsolation");
			swap.emplace(GetIsolatedContextState(a_context));
			if (!swap->Active()) {
				static bool warned{};
				if (!warned) {
					logger::warn("[SSPP] D3D11.1 context-state isolation unavailable; using compatibility state backup");
					warned = true;
				}
				backup = std::make_unique<ScreenSpacePhysicalParticles::ParticleStateBackup>(a_context);
			}
		}

		~ScopedParticleContextState()
		{
			std::optional<ScopedGpuPass> profile;
			if (globals::features::screenSpacePhysicalParticles.settings.detailedProfiling)
				profile.emplace(rendering ? "SSPP::Rendering::StateRestore" : "SSPP::StateRestore");
			backup.reset();
			swap.reset();
		}

		ScopedParticleContextState(const ScopedParticleContextState&) = delete;
		ScopedParticleContextState& operator=(const ScopedParticleContextState&) = delete;

	private:
		std::optional<Util::ScopedContextStateSwap> swap;
		std::unique_ptr<ScreenSpacePhysicalParticles::ParticleStateBackup> backup;
		bool rendering{};
	};

	struct DebugPreviewMarker
	{
		ImVec2 uv{};
		// Preview-UV delta for one short step along the player's facing direction.
		ImVec2 directionUV{};
		bool visible{};
	};

	void DrawDebugPreviewMarker(const DebugPreviewMarker& a_marker)
	{
		if (!a_marker.visible || !std::isfinite(a_marker.uv.x) || !std::isfinite(a_marker.uv.y) ||
			a_marker.uv.x < 0.0F || a_marker.uv.x > 1.0F ||
			a_marker.uv.y < 0.0F || a_marker.uv.y > 1.0F) {
			return;
		}

		const auto minimum = ImGui::GetItemRectMin();
		const auto maximum = ImGui::GetItemRectMax();
		const ImVec2 size{ maximum.x - minimum.x, maximum.y - minimum.y };
		if (size.x <= 0.0F || size.y <= 0.0F)
			return;

		float directionX = a_marker.directionUV.x * size.x;
		float directionY = a_marker.directionUV.y * size.y;
		const float directionLength = std::sqrt(directionX * directionX + directionY * directionY);
		if (!std::isfinite(directionLength) || directionLength <= Util::kZeroVectorEpsilon)
			return;
		directionX /= directionLength;
		directionY /= directionLength;

		const ImVec2 origin{
			minimum.x + a_marker.uv.x * size.x,
			minimum.y + a_marker.uv.y * size.y
		};
		const float arrowLength = std::clamp(std::min(size.x, size.y) * 0.09F, 16.0F, 30.0F);
		const float headLength = std::clamp(arrowLength * 0.34F, 6.0F, 10.0F);
		const float headHalfWidth = headLength * 0.62F;
		const ImVec2 tip{
			origin.x + directionX * arrowLength,
			origin.y + directionY * arrowLength
		};
		const ImVec2 headBase{
			tip.x - directionX * headLength,
			tip.y - directionY * headLength
		};
		const ImVec2 left{
			headBase.x - directionY * headHalfWidth,
			headBase.y + directionX * headHalfWidth
		};
		const ImVec2 right{
			headBase.x + directionY * headHalfWidth,
			headBase.y - directionX * headHalfWidth
		};

		auto* drawList = ImGui::GetWindowDrawList();
		drawList->PushClipRect(minimum, maximum, true);
		drawList->AddLine(origin, headBase, kMarkerOutlineColor, 6.0F);
		drawList->AddLine(origin, headBase, kMarkerAccentColor, 3.0F);
		drawList->AddTriangleFilled(tip, left, right, kMarkerAccentColor);
		drawList->AddTriangle(tip, left, right, kMarkerOutlineColor, 2.0F);
		drawList->AddCircleFilled(origin, 5.0F, kMarkerOutlineColor);
		drawList->AddCircleFilled(origin, 3.0F, kMarkerAccentColor);
		drawList->PopClipRect();
	}

	// Returns true when callers must emit rows and call ImGui::EndTable.
	bool BeginCurrentTotalTable(const char* a_id)
	{
		if (!ImGui::BeginTable(
				a_id,
				3,
				ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH |
					ImGuiTableFlags_RowBg)) {
			return false;
		}
		ImGui::TableSetupColumn(
			T("feature.screen_space_physical_particles.metric", "Metric"),
			ImGuiTableColumnFlags_WidthStretch,
			1.35F);
		ImGui::TableSetupColumn(
			T("feature.screen_space_physical_particles.current_snapshot", "Current snapshot"),
			ImGuiTableColumnFlags_WidthStretch,
			1.0F);
		ImGui::TableSetupColumn(
			T("feature.screen_space_physical_particles.since_reset", "Since reset"),
			ImGuiTableColumnFlags_WidthStretch,
			1.0F);
		ImGui::TableHeadersRow();
		return true;
	}

	void DrawCurrentTotalRow(
		const char* a_label,
		std::string_view a_current,
		std::string_view a_total,
		const char* a_tooltip = nullptr)
	{
		ImGui::TableNextRow();
		ImGui::TableSetColumnIndex(0);
		ImGui::TextWrapped("%s", a_label);
		if (a_tooltip)
			Util::AddTooltip(a_tooltip);
		ImGui::TableSetColumnIndex(1);
		ImGui::TextWrapped("%.*s", static_cast<int>(a_current.size()), a_current.data());
		ImGui::TableSetColumnIndex(2);
		ImGui::TextWrapped("%.*s", static_cast<int>(a_total.size()), a_total.data());
	}

	std::string Count(std::uint64_t a_value)
	{
		return std::format("{}", a_value);
	}

	std::string Ratio(std::uint64_t a_numerator, std::uint64_t a_denominator)
	{
		return a_denominator == 0 ? std::string(kUnavailableValue) :
		                            std::format("{:.1f}%", 100.0 * static_cast<double>(a_numerator) /
															   static_cast<double>(a_denominator));
	}

	bool TreeSection(const char* a_label, const char* a_tooltip = nullptr)
	{
		const bool open = ImGui::TreeNodeEx(a_label, ImGuiTreeNodeFlags_SpanAvailWidth);
		if (a_tooltip)
			Util::AddTooltip(a_tooltip);
		return open;
	}
}

std::pair<std::string, std::vector<std::string>> ScreenSpacePhysicalParticlesFeature::GetFeatureSummary()
{
	return {
		T(
			"feature.screen_space_physical_particles.description",
			"GPU particle physics with world collisions and wind."),
		{ T("feature.screen_space_physical_particles.key_feature_1", "Shared stable-slot GPU particle runtime"),
			T("feature.screen_space_physical_particles.key_feature_2", "Active-list simulation and indirect rendering"),
			T("feature.screen_space_physical_particles.key_feature_3", "Centralized particle and collision diagnostics") }
	};
}

void ScreenSpacePhysicalParticlesFeature::SetEnabled(bool a_enabled)
{
	if (a_enabled)
		runtimeFailed.store(false, std::memory_order_release);
	settings.enabled = a_enabled;
	if (enabled.exchange(a_enabled, std::memory_order_acq_rel) == a_enabled)
		return;
	GameLoaded();
}

void ScreenSpacePhysicalParticlesFeature::PostPostLoad()
{
	ScreenSpacePhysicalParticles::ActorCollisionProvider::GetSingleton().InstallGameUpdateHook();
	ScreenSpacePhysicalParticles::NativeParticles::InstallHooks();
	ScreenSpacePhysicalParticles::ParticleWind::InstallHooks();
	ScreenSpacePhysicalParticles::ActorCoatings::InstallHooks();
}

void ScreenSpacePhysicalParticlesFeature::DataLoaded()
{
	ScreenSpacePhysicalParticles::StressTest::InstallDevBench();
}

void ScreenSpacePhysicalParticlesFeature::SetupResources()
{
	try {
		ScreenSpacePhysicalParticles::ParticlePointLights::GetSingleton().Reset();
		ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().SetupResources(
			static_cast<std::uint32_t>(settings.particleCapacity));
		ScreenSpacePhysicalParticles::RadialDepthCubemap::GetSingleton().SetupResources();
		ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton().SetupResources();
		ScreenSpacePhysicalParticles::ActorCollisionProvider::GetSingleton().SetupResources();
		ScreenSpacePhysicalParticles::EnvironmentalFields::GetSingleton().SetupResources();
		if (auto& native = ScreenSpacePhysicalParticles::NativeParticles::GetSingleton(); native.HooksInstalled() && native.Enabled())
			native.EnsureShaders();
		ScreenSpacePhysicalParticles::ActorCoatings::InstallDrawHooks();
	} catch (const std::exception& error) {
		runtimeFailed.store(true, std::memory_order_release);
		logger::error("[SSPP] Resource setup failed: {}", error.what());
	}
}

void ScreenSpacePhysicalParticlesFeature::Reset()
{
	if (!IsEnabled()) {
		ScreenSpacePhysicalParticles::ActorCollisionProvider::GetSingleton().PrepareRenderFrame(false, false);
		return;
	}
	try {
		ScreenSpacePhysicalParticles::RadialDepthCubemap::GetSingleton().SetupResources();
	} catch (const std::exception& error) {
		runtimeFailed.store(true, std::memory_order_release);
		logger::error("[SSPP] Collision capture setup failed: {}", error.what());
	}
}

// A short cooldown avoids rapid toggling near the cutoff.
void ScreenSpacePhysicalParticlesFeature::UpdateCaptureMotion(float a_deltaTime)
{
	auto* player = globals::game::player;
	const auto* cell = player ? player->GetParentCell() : nullptr;
	if (!cell) {
		captureSceneKey = 0;
		captureTravelSpeed = captureResumeDelay = 0.0F;
		capturePaused = false;
		return;
	}
	const auto key = ScreenSpacePhysicalParticles::GetSceneKey(*cell);
	const auto position = player->GetPosition();
	if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) {
		capturePaused = true;
		return;
	}
	if (key != captureSceneKey)
		captureTravelSpeed = captureResumeDelay = 0.0F;
	else if (a_deltaTime > 0.0F && std::isfinite(a_deltaTime)) {
		captureTravelSpeed = (position - previousCapturePosition).Length() / a_deltaTime;
		captureResumeDelay = settings.capturePauseSpeed > 0.0F && captureTravelSpeed > settings.capturePauseSpeed ?
		                         0.25F :
		                         std::max(0.0F, captureResumeDelay - a_deltaTime);
	}
	previousCapturePosition = position;
	captureSceneKey = key;
	capturePaused = settings.capturePauseSpeed > 0.0F && captureResumeDelay > 0.0F;
}

void ScreenSpacePhysicalParticlesFeature::FailRenderHook(const char* a_hook, const char* a_reason) noexcept
{
	runtimeFailed.store(true, std::memory_order_release);
	logger::error("[SSPP] {} hook failed: {}", a_hook, a_reason);
}

void ScreenSpacePhysicalParticlesFeature::Prepass()
{
	if (!IsEnabled())
		return;
	RunRenderHook("Prepass", [&] {
		CS_GPU_PASS_SELECT(settings.detailedProfiling, "SSPP::PrepassPreparation", "SSPP::Simulation");
		const auto deltaTime = globals::game::ui->GameIsPaused() ? 0.0F : *globals::game::deltaTime;
		const auto providers = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().RequiredCollisionProviders();
		const bool actors = (providers & static_cast<std::uint32_t>(ScreenSpacePhysicalParticles::Core::CollisionQueryPolicy::kActorCapsules)) != 0;
		auto& capture = ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton();
		auto& actorProvider = ScreenSpacePhysicalParticles::ActorCollisionProvider::GetSingleton();
		actorProvider.PublishSelectionLimits({ settings.actorCoatingCount, settings.actorCollisionCount,
			settings.actorCoatingRadius, settings.actorCollisionRadius });
		actorProvider.PrepareRenderFrame(actors || capture.Needed(), actors);
		capture.BeginFrame(deltaTime, actors);
		capture.Capture();
	});
}

bool ScreenSpacePhysicalParticlesFeature::PlanFrame(
	ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime)
{
	auto& fields = ScreenSpacePhysicalParticles::EnvironmentalFields::GetSingleton();
	const auto& heightField = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
	const bool windNeeded = fields.DebugActive() || SnowTransport::needed();
	const bool nativeWind = ScreenSpacePhysicalParticles::ParticleWind::GetSingleton().Needed();
	const auto emptySeconds = a_runtime.UpdateIdle(globals::game::ui->GameIsPaused() ? 0.0F : *globals::game::deltaTime,
		windNeeded || ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().HasPendingImports());
	capturesActive = emptySeconds <= kIdleGraceSeconds || nativeWind;
	const bool fieldsWereActive = std::exchange(fieldsActive,
		capturesActive && (windNeeded || nativeWind || a_runtime.WindEmptySeconds() <= kIdleGraceSeconds));
	simulationActive = emptySeconds <= kIdleGraceSeconds || a_runtime.AnyEventRouteActive();
	if (fieldsWereActive && !fieldsActive)
		fields.ResetWorld();
	return simulationActive || capturesActive || collisionPreviewsRequested || heightField.CaptureRequested() ||
	       heightField.RecaptureRequested() || ScreenSpacePhysicalParticles::RadialDepthCubemap::GetSingleton().RecaptureRequested() ||
	       ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton().Active();
}

bool ScreenSpacePhysicalParticlesFeature::PrepareFrameAndCaptureCollisions(
	ScreenSpacePhysicalParticles::Core::ParticleRuntime& a_runtime)
{
	CS_GPU_PASS_SELECT(settings.detailedProfiling, "SSPP::SimulationPreparation", "SSPP::Simulation");
	const bool updateCollisionDebug = std::exchange(collisionPreviewsRequested, false);
	const auto deltaTime = globals::game::ui->GameIsPaused() ? 0.0F : *globals::game::deltaTime;
	UpdateCaptureMotion(deltaTime);
	auto& heightField = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
	const auto requestedCapacity = static_cast<std::uint32_t>(settings.particleCapacity);
	if (!a_runtime.Ready() || a_runtime.Capacity() != requestedCapacity) {
		a_runtime.SetupResources(requestedCapacity);
	}

	{
		CS_GPU_PASS("SSPP::NativeParticleCollection");
		auto& native = ScreenSpacePhysicalParticles::NativeParticles::GetSingleton();
		try {
			native.Update(deltaTime > 0);
		} catch (const std::exception& error) {
			native.Fail();
			logger::error("[SSPP] Native particle import disabled after a failure: {}", error.what());
		}
	}
	// Any other burst queued after PlanFrame waits for the next frame, which isolates the context.
	const auto requiredProviders = simulationActive ? a_runtime.RequiredCollisionProviders() : 0U;
	auto& fields = ScreenSpacePhysicalParticles::EnvironmentalFields::GetSingleton();
	const bool captureAll = updateCollisionDebug || (capturesActive && fields.NeedsCollisionCaptures());

	if ((requiredProviders & static_cast<std::uint32_t>(ScreenSpacePhysicalParticles::Core::CollisionQueryPolicy::kRadialDepth)) != 0U ||
		captureAll || ScreenSpacePhysicalParticles::RadialDepthCubemap::GetSingleton().RecaptureRequested())
		ScreenSpacePhysicalParticles::RadialDepthCubemap::GetSingleton().Capture(!capturePaused);
	const auto heightFieldProviders =
		static_cast<std::uint32_t>(
			ScreenSpacePhysicalParticles::Core::CollisionQueryPolicy::kSolidHeightField) |
		static_cast<std::uint32_t>(
			ScreenSpacePhysicalParticles::Core::CollisionQueryPolicy::kOverheadHeightField) |
		static_cast<std::uint32_t>(
			ScreenSpacePhysicalParticles::Core::CollisionQueryPolicy::kWaterHeightField);

	const bool captureRequested = heightField.TakeCaptureRequest();
	if ((requiredProviders & heightFieldProviders) != 0U || captureAll || captureRequested ||
		heightField.RecaptureRequested()) {
		heightField.Capture(!capturePaused);
	} else if (a_runtime.EmptySeconds() > kIdleGraceSeconds && heightField.Ready()) {
		// A scrolled capture keeps old texels, so one resumed later must start over.
		heightField.Reset();
	}
	ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton().FinishCapture();

	if (fieldsActive)
		fields.Update(deltaTime);
	ScreenSpacePhysicalParticles::StressTest::UpdateBeforeFrame(a_runtime, deltaTime);
	bool frameReady = false;
	try {
		if (SnowTransport::available())
			SnowTransport::tick(deltaTime);
		if (simulationActive)
			frameReady = a_runtime.RunFrame(deltaTime);
		else
			a_runtime.SkipFrame(deltaTime, HasOverlayWork());
		ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton().Resolve();
	} catch (const std::exception& error) {
		runtimeFailed.store(true, std::memory_order_release);
		logger::error("[SSPP] Frame simulation failed: {}", error.what());
		return false;
	}

	if (updateCollisionDebug) {
		heightField.UpdateDebug(true, true, true);
		ScreenSpacePhysicalParticles::RadialDepthCubemap::GetSingleton().UpdateDebug(true);
	}
	return frameReady;
}

void ScreenSpacePhysicalParticlesFeature::OnBeforeBlendedDecals()
{
	preDecalFramePrepared = false;
	preDecalFrameReady = false;
	if (!IsEnabled())
		return;
	RunRenderHook("OnBeforeBlendedDecals", [&] {
		CS_GPU_PASS("SSPP::PreDecal");
		auto& particleRuntime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
		std::optional<ScopedParticleContextState> stateScope;
		if (PlanFrame(particleRuntime) || particleRuntime.HasStageWork(ScreenSpacePhysicalParticles::Core::ParticleRenderStage::kPreDecal))
			stateScope.emplace(globals::d3d::context);
		preDecalFrameReady = PrepareFrameAndCaptureCollisions(particleRuntime);
		preDecalFramePrepared = true;
		if (preDecalFrameReady) {
			CS_GPU_PASS("SSPP::Rendering::PreDecal");
			particleRuntime.DrawPreDecals();
		}
		particleRuntime.NotifyStageDrawn(ScreenSpacePhysicalParticles::Core::ParticleRenderStage::kPreDecal);
	});
}

void ScreenSpacePhysicalParticlesFeature::BeforeDeferredComposite()
{
	if (!IsEnabled()) {
		preDecalFramePrepared = false;
		preDecalFrameReady = false;
		return;
	}
	RunRenderHook("BeforeDeferredComposite", [&] {
		CS_GPU_PASS("SSPP::SubmissionAndSynchronization");
		auto& particleRuntime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
		const bool prepared = std::exchange(preDecalFramePrepared, false);
		std::optional<ScopedParticleContextState> stateScope;
		if ((!prepared && PlanFrame(particleRuntime)) ||
			particleRuntime.HasStageWork(ScreenSpacePhysicalParticles::Core::ParticleRenderStage::kDeferred))
			stateScope.emplace(globals::d3d::context);
		const bool frameReady = prepared ?
		                            std::exchange(preDecalFrameReady, false) :
		                            PrepareFrameAndCaptureCollisions(particleRuntime);
		{
			CS_GPU_PASS("SSPP::Rendering::Submission");
			if (frameReady)
				particleRuntime.DrawDeferred();
			particleRuntime.NotifyStageDrawn(ScreenSpacePhysicalParticles::Core::ParticleRenderStage::kDeferred);
		}
	});
}

void ScreenSpacePhysicalParticlesFeature::PostComposite()
{
	if (!IsEnabled())
		return;
	RunRenderHook("PostComposite", [&] {
		auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
		if (!runtime.HasStageWork(ScreenSpacePhysicalParticles::Core::ParticleRenderStage::kPostComposite))
			return;
		CS_GPU_PASS("SSPP::SubmissionAndSynchronization");
		ScopedParticleContextState stateScope(globals::d3d::context);
		{
			CS_GPU_PASS("SSPP::Rendering::Submission");
			runtime.DrawPostComposite();
		}
		runtime.NotifyStageDrawn(ScreenSpacePhysicalParticles::Core::ParticleRenderStage::kPostComposite);
	});
}

void ScreenSpacePhysicalParticlesFeature::PostWorld()
{
	if (!IsEnabled())
		return;
	auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	RunRenderHook("PostWorld", [&] {
		auto& fields = ScreenSpacePhysicalParticles::EnvironmentalFields::GetSingleton();
		if (runtime.HasStageWork(ScreenSpacePhysicalParticles::Core::ParticleRenderStage::kPostWorld) || fields.DebugActive() || HasOverlayWork()) {
			CS_GPU_PASS("SSPP::Rendering::Submission");
			ScopedParticleContextState stateScope(globals::d3d::context, true);
			auto* camera = runtime.PendingWorldCamera();
			runtime.DrawPostWorld();
			if (camera)
				fields.DrawDebug(camera, runtime.StereoConstants());
			ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().Draw(camera, runtime.StereoConstants(), runtime.SceneTargetIsGamma());
			ScreenSpacePhysicalParticles::FlameCards::GetSingleton().Draw(camera, runtime.StereoConstants(), runtime.SceneTargetIsGamma());
		}
		ScreenSpacePhysicalParticles::StressTest::UpdateAfterFrame(runtime);
	});
}

bool ScreenSpacePhysicalParticlesFeature::ShouldSkipRenderPass(const RE::BSRenderPass* a_pass)
{
	return a_pass->geometry && a_pass->geometry->GetType() == RE::BSGeometry::Type::kParticles &&
	       (ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().Replaces(a_pass->geometry) ||
			   ScreenSpacePhysicalParticles::FlameCards::GetSingleton().Replaces(a_pass->geometry));
}

void ScreenSpacePhysicalParticlesFeature::OnSceneTransitionReset(bool)
{
	ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().Reset();
	ScreenSpacePhysicalParticles::FlameCards::GetSingleton().Reset();
}

void ScreenSpacePhysicalParticlesFeature::GameLoaded()
{
	auto& particleRuntime =
		ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	ScreenSpacePhysicalParticles::StressTest::RequestStopForGameReset();
	ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().StopAccepting();
#ifdef DEVBENCH_BRIDGE_ENABLED
	ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().ResetExperiments();
#endif
	ScreenSpacePhysicalParticles::RadialDepthCubemap::GetSingleton().Reset();
	ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton().Reset();
	ScreenSpacePhysicalParticles::ActorCollisionProvider::GetSingleton().Reset();
	ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton().requested.store(false);
	ScreenSpacePhysicalParticles::EnvironmentalFields::GetSingleton().Reset();
	ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().Reset();
	ScreenSpacePhysicalParticles::FlameCards::GetSingleton().Reset();
	particleRuntime.Reset();
}

void ScreenSpacePhysicalParticlesFeature::ClearShaderCache()
{
	ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton().ClearShaderCache();
	ScreenSpacePhysicalParticles::RadialDepthCubemap::GetSingleton().ClearShaderCache();
	ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton().ClearShaderCache();
	ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().ClearShaderCache();
	ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().ClearShaderCache();
	ScreenSpacePhysicalParticles::ParticlePointLights::GetSingleton().ClearShaderCache();
	ScreenSpacePhysicalParticles::EnvironmentalFields::GetSingleton().ClearShaderCache();
	ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().ClearShaderCache();
	ScreenSpacePhysicalParticles::FlameCards::GetSingleton().ClearShaderCache();
}

namespace
{
	/** @brief Sums the profiler statistics of passes under any prefix, skipping excluded prefixes. */
	Profiler::TimerResult AggregateTimings(const std::vector<Profiler::TimerResult>& a_statistics,
		std::span<const std::string_view> a_prefixes, std::span<const std::string_view> a_excluded = {})
	{
		const auto startsWithAny = [](const std::string& a_name, std::span<const std::string_view> a_list) {
			return std::ranges::any_of(a_list, [&](std::string_view a_prefix) { return a_name.starts_with(a_prefix); });
		};
		Profiler::TimerResult total;
		for (const auto& timing : a_statistics) {
			if (!timing.valid || !startsWithAny(timing.name, a_prefixes) || startsWithAny(timing.name, a_excluded))
				continue;
			total.valid = true;
			total.gpuTimeMs += timing.activeGpu ? timing.gpuTimeMs : 0.0F;
			total.cpuTimeMs += timing.activeCpu ? timing.cpuTimeMs : 0.0F;
			total.avgMs += timing.avgMs;
			// Summed percentiles bound the combined p95 from above.
			total.p95Ms += timing.p95Ms;
			total.cpuAvgMs += timing.cpuAvgMs;
		}
		return total;
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawSettings()
{
	bool masterEnabled = settings.enabled;
	if (UI::Checkbox(T("feature.screen_space_physical_particles.enabled", "Enable SSPP"), &masterEnabled))
		SetEnabled(masterEnabled);
	if (runtimeFailed.load(std::memory_order_acquire))
		ImGui::TextColored(Util::Colors::GetError(), "%s", T("feature.screen_space_physical_particles.failed_at_runtime", "Physical Particles stopped after a runtime failure. Toggle the feature or clear the shader cache to retry."));
	const Util::DisableGuard disabled(!IsEnabled());

	static int page = 0;
	const std::array pages{ T("feature.screen_space_physical_particles.ui.particle_budgets", "Particle budgets"), T("feature.screen_space_physical_particles.ui.collision_captures", "Collision captures"), T("feature.screen_space_physical_particles.ui.navier_stokes_wind", "Wind field"), UI::DeveloperPage(T("feature.screen_space_physical_particles.ui.diagnostics_testing", "Diagnostics & testing")), T("feature.screen_space_physical_particles.native_particles", "Native particles"), T("feature.screen_space_physical_particles.actor_coating", "Actor Coating") };
	UI::Pages("##SSPPSettings", page, pages);
	collisionPreviewsRequested = page == 1;
	if (page == 5) {
		DrawActorCoatingPage();
		return;
	}
	if (page == 4) {
		DrawNativeParticlesPage();
		return;
	}
	if (page == 2) {
		DrawWindFieldPage();
		return;
	}
	if (page == 0) {
		DrawBudgetsPage();
		return;
	}
	if (page == 3) {
		DrawDiagnosticsPage();
		return;
	}
	if (page == 1) {
		DrawCollisionCapturesPage();
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawNativeParticlesPage()
{
	ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().DrawSettings();
	ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().DrawSettings();
	ScreenSpacePhysicalParticles::FlameCards::GetSingleton().DrawSettings();
}

void ScreenSpacePhysicalParticlesFeature::DrawActorCoatingPage()
{
	ImGui::SliderInt(T("feature.screen_space_physical_particles.maximum_actors", "Maximum actors"), &settings.actorCoatingCount, 1, SSPP_RESIDENT_ACTORS);
	ImGui::SliderFloat(T("feature.screen_space_physical_particles.maximum_radius", "Maximum radius"), &settings.actorCoatingRadius, ScreenSpacePhysicalParticles::SettingsLimits::kActorRadiusMin, ScreenSpacePhysicalParticles::SettingsLimits::kActorRadiusMax, "%.0f units");
	ImGui::SliderInt(T("feature.screen_space_physical_particles.maximum_colliding_actors", "Maximum colliding actors"), &settings.actorCollisionCount, 1, std::min(settings.actorCoatingCount, SSPP_ACTOR_COLLISION_ACTORS));
	ImGui::SliderFloat(T("feature.screen_space_physical_particles.maximum_colliding_radius", "Maximum colliding radius"), &settings.actorCollisionRadius, ScreenSpacePhysicalParticles::SettingsLimits::kActorRadiusMin, settings.actorCoatingRadius, "%.0f units");
	settings.actorCollisionCount = std::min(settings.actorCollisionCount, settings.actorCoatingCount);
	settings.actorCollisionRadius = std::min(settings.actorCollisionRadius, settings.actorCoatingRadius);
	auto& coatings = ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton();
	const auto fixed = coatings.EstimatedVRAMMiB(settings.actorCoatingCount, settings.actorCollisionCount);
	const auto uv = coatings.SharedUVEstimateMiB(settings.actorCoatingCount);
	ImGui::Text(T("feature.screen_space_physical_particles.vram_budget", "VRAM at the actor limit: %.1f MiB (%.1f buffers + %.1f estimated shared UVs)"), fixed + uv, fixed, uv);
	Util::AddTooltip(T("feature.screen_space_physical_particles.vram_tooltip", "16 coated surfaces per resident actor, shared across the pool and allocated as actors get coated. UV estimate scales the current cache; before sampling, assumes 100k unique triangles per actor. Radius affects occupancy, not capacity. Reducing limits releases unused capacity once resident marks no longer occupy it."));
	ImGui::Text(T("feature.screen_space_physical_particles.vram_allocated", "Currently allocated: %.1f MiB, including shared UVs"), coatings.AllocatedVRAMMiB());
	return;
}

void ScreenSpacePhysicalParticlesFeature::DrawWindFieldPage()
{
	ScreenSpacePhysicalParticles::EnvironmentalFields::GetSingleton().DrawSettings();
	return;
}

void ScreenSpacePhysicalParticlesFeature::DrawBudgetsPage()
{
	auto& particleRuntime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x, 360.0F));
	ScreenSpacePhysicalParticles::DrawParticleCapacity(
		T("feature.screen_space_physical_particles.particle_capacity", "Global particle capacity"),
		particleCapacityDraft);
	if (ImGui::IsItemDeactivatedAfterEdit())
		settings.particleCapacity = particleCapacityDraft;
	Util::AddTooltip(T(
		"feature.screen_space_physical_particles.particle_capacity_tooltip",
		"Shared particle capacity. Changing it clears current particles."));

	const auto& snapshot = particleRuntime.Diagnostics();
	const auto activeCount = static_cast<std::uint64_t>(snapshot.dynamicCount) + snapshot.persistentCount;
	const auto capacity = static_cast<std::uint64_t>(particleRuntime.Capacity());
	const auto allocated = static_cast<std::uint64_t>(snapshot.allocatedCount);
	const float utilization = capacity == 0 ? 0.0F :
	                                          std::clamp(static_cast<float>(allocated) / static_cast<float>(capacity), 0.0F, 1.0F);
	const auto utilizationLabel = fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.allocated_active_capacity_1f", "{} allocated | {} active | {} capacity ({:.1f}%)")),
		allocated,
		activeCount,
		capacity,
		utilization * 100.0F);
	ImGui::ProgressBar(utilization, { -1.0F, 0.0F }, utilizationLabel.c_str());
	for (const auto& feature : particleRuntime.FeatureInfos()) {
		std::string name = feature.stableKey;
		if (auto* owner = Feature::FindFeatureByShortName(feature.stableKey))
			name = owner->GetDisplayName();
		else if (feature.stableKey == "SSPP.Debug")
			name = T("feature.screen_space_physical_particles.test_particles", "Test particles");
		ImGui::Text(T("feature.screen_space_physical_particles.feature_occupancy", "%s: %u live / %u limit"),
			name.c_str(), feature.liveParticles, feature.maximumLiveParticles);
	}
	if (!snapshot.valid)
		ImGui::TextDisabled("%s", T("feature.screen_space_physical_particles.diagnostics_warming_up", "GPU diagnostics are warming up (asynchronous readback)."));
	UI::SliderFloat(T("feature.screen_space_physical_particles.maximum_emitter_distance", "Maximum Emitter Distance"),
		&settings.maximumEmitterDistanceMeters, 0.0F, ScreenSpacePhysicalParticles::SettingsLimits::kEmitterDistanceMax, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
	Util::AddTooltip(T("feature.screen_space_physical_particles.maximum_emitter_distance_tooltip",
		"Distance from the player to the emitter origin. Outside this radius, emission and accumulation pause. 0 = unlimited."));
	if (ImGui::Button(T("feature.screen_space_physical_particles.reset_particle_pool", "Reset particle pool"))) {
		particleRuntime.Reset();
		debugBurstRejected = false;
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawDiagnosticsPage()
{
	auto& particleRuntime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	ImGui::Checkbox(T("feature.screen_space_physical_particles.detailed_profiling", "Detailed profiling"), &settings.detailedProfiling);
	Util::AddTooltip(T("feature.screen_space_physical_particles.detailed_profiling_tooltip", "Shows individual CPU/GPU passes. Extra timestamp queries add profiling overhead."));
	ImGui::BeginDisabled(
		!particleRuntime.Ready() && !ScreenSpacePhysicalParticles::StressTest::Running());
	if (ImGui::Button(ScreenSpacePhysicalParticles::StressTest::Running() ? T("feature.screen_space_physical_particles.ui.stop_stress_test", "Stop stress test") : T("feature.screen_space_physical_particles.ui.run_stress_test_60_s", "Run stress test (60 s)"))) {
		ScreenSpacePhysicalParticles::StressTest::Toggle(particleRuntime);
	}
	ImGui::EndDisabled();
	const auto stressTestTooltip = I18n::GetSingleton()->Format(
		"feature.screen_space_physical_particles.toggle_stress_test_tooltip",
		{ { "log", std::string(Plugin::LOG_NAME) } },
		"Starts or stops a 60-second SSPP benchmark. It applies a bounded, capacity-scaled debug-particle load, samples each asynchronously collected profiler frame once, and writes detailed results to {log}.log and SSPPStressTest.log. Time and injection pause while the game is paused.");
	Util::AddTooltip(stressTestTooltip.c_str());
	if (ScreenSpacePhysicalParticles::StressTest::Running()) {
		const auto duration = ScreenSpacePhysicalParticles::StressTest::DurationSeconds();
		const auto remaining =
			std::max(duration - ScreenSpacePhysicalParticles::StressTest::ElapsedSeconds(), 0.0F);
		const bool waiting = ScreenSpacePhysicalParticles::StressTest::Waiting(particleRuntime);
		const auto status = waiting ?
		                        fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.waiting_while_paused_not_ready_1f_s_remaining_frames_profiler_samples", "Waiting while paused/not ready | {:.1f} s remaining | {} frames | {} profiler samples")),
									remaining,
									ScreenSpacePhysicalParticles::StressTest::RuntimeFrames(),
									ScreenSpacePhysicalParticles::StressTest::ProfilerSamples()) :
		                        fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.running_1f_s_remaining_frames_profiler_samples", "Running | {:.1f} s remaining | {} frames | {} profiler samples")),
									remaining,
									ScreenSpacePhysicalParticles::StressTest::RuntimeFrames(),
									ScreenSpacePhysicalParticles::StressTest::ProfilerSamples());
		ImGui::ProgressBar(
			std::clamp(
				ScreenSpacePhysicalParticles::StressTest::ElapsedSeconds() / duration, 0.0F, 1.0F),
			{ -1.0F, 0.0F },
			status.c_str());
		if (waiting) {
			ImGui::TextDisabled(
				"%s",
				T(
					"feature.screen_space_physical_particles.stress_test_waiting",
					"No benchmark time or particles are added until unpaused gameplay resumes."));
		}
	} else {
		const auto lastResult = ScreenSpacePhysicalParticles::StressTest::LastResult();
		ImGui::TextWrapped(
			"%.*s", static_cast<int>(lastResult.size()), lastResult.data());
	}

	ImGui::BeginDisabled(!particleRuntime.Ready());
	if (ImGui::Button(T("feature.screen_space_physical_particles.emit_debug_burst", "Emit test particles"))) {
		debugBurstRejected = !EmitDebugBurst();
	}
	ImGui::EndDisabled();
	Util::AddTooltip(T(
		"feature.screen_space_physical_particles.emit_debug_burst_tooltip",
		"Emits a white test burst through the shared particle system."));

	if (debugBurstRejected) {
		ImGui::TextColored(
			globals::menu->GetTheme().StatusPalette.Error,
			"%s",
			T(
				"feature.screen_space_physical_particles.debug_burst_rejected",
				"The test burst was rejected because the CPU command queue is full."));
	}

	const auto& particleDiagnostics = particleRuntime.Diagnostics();
	if (!particleDiagnostics.valid) {
		ImGui::TextDisabled(
			"%s",
			T(
				"feature.screen_space_physical_particles.diagnostics_warming_up",
				"GPU diagnostics are warming up (asynchronous readback)."));
	} else {
		const auto activeCount = static_cast<std::uint64_t>(particleDiagnostics.dynamicCount) +
		                         particleDiagnostics.persistentCount;
		DrawPoolOverview(particleDiagnostics);
		DrawPoolEmissionSection(particleDiagnostics, activeCount);
		DrawSimulationPersistenceSection(particleDiagnostics);
		DrawCollisionQueriesSection(particleDiagnostics);
		DrawEmitterPressureSection(particleDiagnostics);
		DrawLifecycleEventsSection(particleDiagnostics);
		DrawRendererRegistrySection(particleDiagnostics);
	}
	DrawPerformanceTimingsSection();
}

void ScreenSpacePhysicalParticlesFeature::DrawPoolOverview(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics)
{
	auto& particleRuntime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	const auto& particleDiagnostics = a_diagnostics;
	const auto snapshotAge = particleRuntime.FrameCounter() >= particleDiagnostics.sampledFrame ?
	                             particleRuntime.FrameCounter() - particleDiagnostics.sampledFrame :
	                             0ULL;
	const auto capacity = static_cast<std::uint64_t>(particleDiagnostics.capacity);
	const auto allocated = static_cast<std::uint64_t>(particleDiagnostics.allocatedCount);

	const int summaryColumns = ImGui::GetContentRegionAvail().x >= ImGui::GetFontSize() * 40 ? 4 : 2;
	if (ImGui::BeginTable(
			"SSPPPoolOverview",
			summaryColumns,
			ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV)) {
		const auto summary = [](const char* a_label, const std::string& a_value, const char* a_tooltip) {
			ImGui::TableNextColumn();
			ImGui::TextDisabled("%s", a_label);
			if (a_tooltip)
				Util::AddTooltip(a_tooltip);
			ImGui::SameLine();
			ImGui::TextWrapped("%s", a_value.c_str());
		};
		summary(
			T("feature.screen_space_physical_particles.free", "Free"),
			Count(particleDiagnostics.freeCount),
			T("feature.screen_space_physical_particles.free_tooltip", "Stable slots currently available for allocation."));
		summary(
			T("feature.screen_space_physical_particles.high_water", "High-water"),
			Count(particleDiagnostics.highWaterMark),
			T("feature.screen_space_physical_particles.high_water_tooltip", "Largest allocated-slot count observed since the pool was reset."));
		summary(
			T("feature.screen_space_physical_particles.emitters_summary", "Emitters"),
			std::format("{} / {}", particleDiagnostics.activeEmitters,
				ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaxPersistentEmitters),
			T("feature.screen_space_physical_particles.live_emitters_tooltip", "Persistent emitters active in the sampled frame."));
		summary(
			T("feature.screen_space_physical_particles.snapshot", "Snapshot"),
			fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.f_old", "#{} | {}f old")), particleDiagnostics.sampledFrame, snapshotAge),
			T("feature.screen_space_physical_particles.snapshot_tooltip", "Frame number and age of the latest GPU readback."));
		ImGui::EndTable();
	}
	const auto accountedSlots = static_cast<std::uint64_t>(particleDiagnostics.freeCount) + allocated;
	if (accountedSlots != capacity) {
		ImGui::TextColored(
			globals::menu->GetTheme().StatusPalette.Error,
			"%s",
			fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.pool_accounting_mismatch_free_allocated_capacity", "Pool accounting mismatch: free ({}) + allocated ({}) = {}, capacity = {}")),
				particleDiagnostics.freeCount,
				particleDiagnostics.allocatedCount,
				accountedSlots,
				capacity)
				.c_str());
		Util::AddTooltip(T(
			"feature.screen_space_physical_particles.pool_mismatch_tooltip",
			"This invariant should always hold. A mismatch indicates allocator corruption or counters sampled across an invalid reset boundary."));
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawPoolEmissionSection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics, std::uint64_t a_activeCount)
{
	const auto& particleDiagnostics = a_diagnostics;
	if (TreeSection(
			T("feature.screen_space_physical_particles.pool_emission", "Pool and emission"),
			T("feature.screen_space_physical_particles.pool_emission_tooltip", "Current columns are sampled GPU state. Cumulative columns count work since the particle pool was reset."))) {
		if (BeginCurrentTotalTable("SSPPPoolEmissionDiagnostics")) {
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.allocated", "Allocated slots"),
				Count(particleDiagnostics.allocatedCount),
				kUnavailableValue);
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.active", "Active particles"),
				Count(a_activeCount),
				kUnavailableValue);
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.burst_requests", "Burst requests"),
				kUnavailableValue,
				Count(particleDiagnostics.burstRequests));
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.requested", "Particles requested"),
				kUnavailableValue,
				Count(particleDiagnostics.requestedParticles));
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.granted", "Particles granted"),
				kUnavailableValue,
				Count(particleDiagnostics.grantedParticles));
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.dropped", "Particles dropped"),
				kUnavailableValue,
				Count(particleDiagnostics.droppedParticles));
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.grant_ratio", "Grant ratio"),
				kUnavailableValue,
				Ratio(particleDiagnostics.grantedParticles, particleDiagnostics.requestedParticles),
				T("feature.screen_space_physical_particles.grant_ratio_tooltip", "Particles granted divided by particles requested since reset."));
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.drop_ratio", "Drop ratio"),
				kUnavailableValue,
				Ratio(particleDiagnostics.droppedParticles, particleDiagnostics.requestedParticles),
				T("feature.screen_space_physical_particles.drop_ratio_tooltip", "Particles dropped divided by particles requested since reset."));
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.recycled", "Particles recycled"),
				kUnavailableValue,
				Count(particleDiagnostics.recycledParticles));
			ImGui::EndTable();
		}
		ImGui::TreePop();
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawSimulationPersistenceSection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics)
{
	auto& particleRuntime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	const auto& particleDiagnostics = a_diagnostics;
	if (TreeSection(
			T("feature.screen_space_physical_particles.simulation_persistence", "Simulation and persistent lists"),
			T("feature.screen_space_physical_particles.simulation_persistence_tooltip", "Groups are the 64-thread simulation groups needed for the sampled active count. Transitions are cumulative since reset."))) {
		const std::array<const char*, ScreenSpacePhysicalParticles::Core::ParticleRuntime::kSimulationClassCount>
			classNames{
				T("feature.screen_space_physical_particles.simulation_none", "No collision"),
				T("feature.screen_space_physical_particles.simulation_world", "World"),
				T("feature.screen_space_physical_particles.simulation_world_water", "World + water"),
				T("feature.screen_space_physical_particles.simulation_world_player", "World + player")
			};
		if (BeginCurrentTotalTable("SSPPSimulationDiagnostics")) {
			for (std::uint32_t index = 0; index < classNames.size(); ++index) {
				const auto active = particleDiagnostics.activeBySimulationClass[index];
				DrawCurrentTotalRow(
					classNames[index],
					fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.particles_groups", "{} particles | {} groups")), active, (active + 63U) / 64U),
					fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.transitions", "{} transitions")), particleDiagnostics.dynamicTransitions[index]));
			}
			ImGui::EndTable();
		}

		const auto persistentListInfos = particleRuntime.PersistentListInfos();
		bool hasPersistentListActivity = false;
		for (const auto& list : persistentListInfos)
			hasPersistentListActivity = hasPersistentListActivity || list.activeCount != 0 ||
			                            particleDiagnostics.persistentTransitions[list.id] != 0;
		if (!hasPersistentListActivity) {
			ImGui::TextDisabled(
				"%s",
				T("feature.screen_space_physical_particles.no_persistent_activity", "No persistent-list activity in this snapshot."));
		} else if (BeginCurrentTotalTable("SSPPPersistentListDiagnostics")) {
			for (const auto& list : persistentListInfos) {
				const auto transitions = particleDiagnostics.persistentTransitions[list.id];
				if (list.activeCount == 0 && transitions == 0)
					continue;
				DrawCurrentTotalRow(
					std::format("{} [{}]", list.name, list.id).c_str(),
					fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.persistent_particles_groups", "{} / {} particles | {} groups")), list.activeCount, list.capacity,
						(list.activeCount + 63U) / 64U),
					fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.transitions", "{} transitions")), transitions),
					fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.owner_feature_maintenance_every_3f_s", "Owner feature {} | maintenance every {:.3f} s")), list.ownerFeature,
						list.maintenanceIntervalSeconds)
						.c_str());
			}
			ImGui::EndTable();
		}
		ImGui::TreePop();
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawCollisionQueriesSection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics)
{
	const auto& particleDiagnostics = a_diagnostics;
	if (TreeSection(
			T("feature.screen_space_physical_particles.collision_diagnostics", "Collision queries and responses"),
			T("feature.screen_space_physical_particles.collision_diagnostics_tooltip", "Query, hit, and response counters are cumulative since the pool was reset."))) {
		if (ImGui::BeginTable(
				"SSPPCollisionQueries",
				4,
				ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH |
					ImGuiTableFlags_RowBg)) {
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.channel", "Channel"));
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.queries", "Queries"));
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.hits", "Hits"));
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.hit_rate", "Hit rate"));
			ImGui::TableHeadersRow();
			const std::array<const char*, 3> channels{
				T("feature.screen_space_physical_particles.world", "World"),
				T("feature.screen_space_physical_particles.water", "Water"),
				T("feature.screen_space_physical_particles.player", "Player")
			};
			for (std::uint32_t index = 0; index < channels.size(); ++index) {
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextDisabled("%s", channels[index]);
				ImGui::TableSetColumnIndex(1);
				ImGui::Text("%llu", particleDiagnostics.collisionQueries[index]);
				ImGui::TableSetColumnIndex(2);
				ImGui::Text("%llu", particleDiagnostics.collisionHits[index]);
				ImGui::TableSetColumnIndex(3);
				ImGui::TextUnformatted(
					Ratio(particleDiagnostics.collisionHits[index], particleDiagnostics.collisionQueries[index]).c_str());
			}
			ImGui::EndTable();
		}
		ImGui::Spacing();
		if (ImGui::BeginTable(
				"SSPPCollisionResponses",
				2,
				ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH |
					ImGuiTableFlags_RowBg)) {
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.response", "Response"));
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.since_reset", "Since reset"));
			ImGui::TableHeadersRow();
			const std::array<const char*, 7> responses{
				T("feature.screen_space_physical_particles.response_ignore", "Ignore"),
				T("feature.screen_space_physical_particles.response_bounce", "Bounce"),
				T("feature.screen_space_physical_particles.response_slide", "Slide"),
				T("feature.screen_space_physical_particles.response_settle", "Settle"),
				T("feature.screen_space_physical_particles.response_stick", "Stick"),
				T("feature.screen_space_physical_particles.response_kill", "Kill"),
				T("feature.screen_space_physical_particles.response_event_kill", "Emit event + kill")
			};
			for (std::uint32_t index = 0; index < responses.size(); ++index) {
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextDisabled("%s", responses[index]);
				ImGui::TableSetColumnIndex(1);
				ImGui::Text("%llu", particleDiagnostics.collisionResponses[index]);
			}
			ImGui::EndTable();
		}
		ImGui::TreePop();
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawEmitterPressureSection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics)
{
	const auto& particleDiagnostics = a_diagnostics;
	if (TreeSection(
			T("feature.screen_space_physical_particles.emitter_pressure", "Emitter pressure"),
			T("feature.screen_space_physical_particles.emitter_pressure_tooltip", "Live emitter counts are current; command and emission counters are cumulative since reset."))) {
		if (BeginCurrentTotalTable("SSPPEmitterDiagnostics")) {
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.live_emitters", "Live emitters"),
				std::format("{} / {}", particleDiagnostics.activeEmitters,
					ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaxPersistentEmitters),
				kUnavailableValue);
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.emitter_creates", "Creates applied"), kUnavailableValue, Count(particleDiagnostics.emitterCreatesApplied));
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.emitter_updates", "Updates applied"), kUnavailableValue, Count(particleDiagnostics.emitterUpdatesApplied));
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.emitter_destroys", "Destroys applied"), kUnavailableValue, Count(particleDiagnostics.emitterDestroysApplied));
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.persistent_requests", "Persistent emission requests"), kUnavailableValue, Count(particleDiagnostics.persistentRequests));
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.persistent_requested", "Persistent particles requested"), kUnavailableValue, Count(particleDiagnostics.persistentParticlesRequested));
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.persistent_granted", "Persistent particles granted"), kUnavailableValue, Count(particleDiagnostics.persistentParticlesGranted));
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.persistent_dropped", "Persistent particles dropped"), kUnavailableValue, Count(particleDiagnostics.persistentParticlesDropped));
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.persistent_grant_ratio", "Persistent grant ratio"),
				kUnavailableValue,
				Ratio(particleDiagnostics.persistentParticlesGranted, particleDiagnostics.persistentParticlesRequested));
			DrawCurrentTotalRow(
				T("feature.screen_space_physical_particles.persistent_drop_ratio", "Persistent drop ratio"),
				kUnavailableValue,
				Ratio(particleDiagnostics.persistentParticlesDropped, particleDiagnostics.persistentParticlesRequested));
			ImGui::EndTable();
		}

		ImGui::TreePop();
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawLifecycleEventsSection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics)
{
	auto& particleRuntime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	const auto& particleDiagnostics = a_diagnostics;
	const bool hasLifecycleActivity = particleDiagnostics.staleReferences != 0 ||
	                                  particleDiagnostics.duplicateRoutes != 0 || particleDiagnostics.invalidDestinations != 0 ||
	                                  particleDiagnostics.quarantinedParticles != 0 || particleDiagnostics.freeReturns != 0 ||
	                                  particleDiagnostics.maintenanceRuns != 0;
	const bool hasEventActivity = particleDiagnostics.eventsProduced != 0 ||
	                              particleDiagnostics.eventsConsumed != 0 || particleDiagnostics.eventOverflows != 0;
	const bool hasErrors = particleDiagnostics.invalidProfiles != 0 ||
	                       particleDiagnostics.listOverflows != 0 || particleDiagnostics.invalidCollisionRules != 0 ||
	                       particleDiagnostics.invalidEmitterCommands != 0 || particleDiagnostics.requestArenaOverflows != 0 ||
	                       particleDiagnostics.rejectedEmitterCommands != 0 || particleDiagnostics.rejectedEmitterHandles != 0;
	if ((hasLifecycleActivity || hasEventActivity || hasErrors) && TreeSection(
																	   T("feature.screen_space_physical_particles.lifecycle_events_errors", "Lifecycle, events, and errors"),
																	   T("feature.screen_space_physical_particles.lifecycle_events_errors_tooltip", "Cumulative lifecycle, event and error counters since reset."))) {
		if (BeginCurrentTotalTable("SSPPLifecycleDiagnostics")) {
			const auto nonzero = [&](const char* a_label, std::uint64_t a_value, const char* a_tooltip = nullptr) {
				if (a_value != 0)
					DrawCurrentTotalRow(a_label, kUnavailableValue, Count(a_value), a_tooltip);
			};
			nonzero(T("feature.screen_space_physical_particles.maintenance_runs", "Maintenance runs"), particleDiagnostics.maintenanceRuns);
			nonzero(T("feature.screen_space_physical_particles.free_returns", "Free returns"), particleDiagnostics.freeReturns);
			nonzero(T("feature.screen_space_physical_particles.quarantined", "Quarantined particles"), particleDiagnostics.quarantinedParticles);
			nonzero(T("feature.screen_space_physical_particles.events_produced", "Events produced"), particleDiagnostics.eventsProduced);
			nonzero(T("feature.screen_space_physical_particles.events_consumed", "Events consumed"), particleDiagnostics.eventsConsumed);
			nonzero(T("feature.screen_space_physical_particles.stale_references", "Stale references"), particleDiagnostics.staleReferences);
			nonzero(T("feature.screen_space_physical_particles.duplicate_routes", "Duplicate routes"), particleDiagnostics.duplicateRoutes);
			nonzero(T("feature.screen_space_physical_particles.invalid_destinations", "Invalid destinations"), particleDiagnostics.invalidDestinations);
			nonzero(T("feature.screen_space_physical_particles.invalid_profiles", "Invalid profiles"), particleDiagnostics.invalidProfiles);
			nonzero(T("feature.screen_space_physical_particles.list_overflows", "List overflows"), particleDiagnostics.listOverflows);
			nonzero(T("feature.screen_space_physical_particles.event_overflows", "Event overflows"), particleDiagnostics.eventOverflows);
			nonzero(T("feature.screen_space_physical_particles.invalid_collision_rules", "Invalid collision rules"), particleDiagnostics.invalidCollisionRules);
			nonzero(T("feature.screen_space_physical_particles.invalid_emitter_commands", "Invalid emitter commands"), particleDiagnostics.invalidEmitterCommands);
			nonzero(T("feature.screen_space_physical_particles.request_arena_overflows", "Request-arena overflows"), particleDiagnostics.requestArenaOverflows);
			nonzero(T("feature.screen_space_physical_particles.emission_chunk_overflows", "Emission-chunk overflows"), particleDiagnostics.emissionChunkOverflows);
			nonzero(T("feature.screen_space_physical_particles.rejected_emitter_commands", "CPU-rejected emitter commands"), particleDiagnostics.rejectedEmitterCommands);
			nonzero(T("feature.screen_space_physical_particles.rejected_emitter_handles", "CPU-rejected emitter handles"), particleDiagnostics.rejectedEmitterHandles);
			ImGui::EndTable();
		}
		if (hasEventActivity) {
			for (const auto& route : particleRuntime.EventRouteInfos()) {
				if (route.produced != 0 || route.consumed != 0) {
					ImGui::BulletText(
						T("feature.screen_space_physical_particles.ui.s_u_u_produced_u_consumed", "%s [%u]: %u produced | %u consumed"),
						route.name.c_str(),
						route.id,
						route.produced,
						route.consumed);
					const auto tooltip = fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.owner_feature", "Owner feature: {}")), route.ownerFeature);
					Util::AddTooltip(tooltip.c_str());
				}
			}
		}
		ImGui::TreePop();
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawRendererRegistrySection(const ScreenSpacePhysicalParticles::Core::DiagnosticsSnapshot& a_diagnostics)
{
	auto& particleRuntime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	const auto& particleDiagnostics = a_diagnostics;
	if (TreeSection(
			T("feature.screen_space_physical_particles.renderer_diagnostics", "Registered renderers"),
			T("feature.screen_space_physical_particles.renderer_diagnostics_tooltip", "Registered renderers and their latest GPU visibility counts."))) {
		const auto rendererInfos = particleRuntime.RendererInfos();
		if (ImGui::BeginTable(
				"SSPPRendererRegistry",
				3,
				ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH |
					ImGuiTableFlags_RowBg)) {
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.renderer", "Renderer"), ImGuiTableColumnFlags_WidthStretch, 1.5F);
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.state", "State"), ImGuiTableColumnFlags_WidthStretch, 0.8F);
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.visible_column", "Visible"), ImGuiTableColumnFlags_WidthStretch, 0.6F);
			ImGui::TableHeadersRow();
			for (const auto& renderer : rendererInfos) {
				const char* state = !renderer.enabled         ? T("feature.screen_space_physical_particles.ui.disabled", "disabled") :
				                    !renderer.rendererPresent ? T("feature.screen_space_physical_particles.ui.missing", "missing") :
				                    !renderer.ready           ? T("feature.screen_space_physical_particles.ui.warming", "warming") :
				                                                T("feature.screen_space_physical_particles.ui.ready", "ready");
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextWrapped("%u: %s", renderer.id, renderer.name.c_str());
				const auto tooltip = fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.stable_key", "Stable key: {}")), renderer.stableKey);
				Util::AddTooltip(tooltip.c_str());
				ImGui::TableSetColumnIndex(1);
				ImGui::TextWrapped("%s", state);
				ImGui::TableSetColumnIndex(2);
				ImGui::Text("%u", renderer.visibleCount);
			}
			if (rendererInfos.empty()) {
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextDisabled("%s", T("feature.screen_space_physical_particles.no_renderers", "No renderers registered"));
			}
			ImGui::EndTable();
		}
		ImGui::Spacing();
		if (BeginCurrentTotalTable("SSPPRendererCounters")) {
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.registered", "Registered classes"), Count(particleDiagnostics.registeredRenderClasses), kUnavailableValue);
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.render_candidates", "Render candidates"), Count(particleDiagnostics.renderCandidates), kUnavailableValue);
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.visible", "Visible particles"), Count(particleDiagnostics.visibleCount), kUnavailableValue);
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.frustum_culled", "Frustum culled"), Count(particleDiagnostics.frustumCulled), kUnavailableValue);
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.distance_culled", "Distance culled"), Count(particleDiagnostics.distanceCulled), kUnavailableValue);
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.classifier_culled", "Classifier culled"), Count(particleDiagnostics.culledCount), kUnavailableValue);
			DrawCurrentTotalRow(T("feature.screen_space_physical_particles.disabled_missing", "Disabled/missing renderer rejects"), Count(particleDiagnostics.disabledOrMissingRenderers), kUnavailableValue);
			if (particleDiagnostics.invalidRenderClasses != 0)
				DrawCurrentTotalRow(T("feature.screen_space_physical_particles.invalid_render_classes", "Invalid render classes"), Count(particleDiagnostics.invalidRenderClasses), kUnavailableValue);
			if (particleDiagnostics.renderStaleReferences != 0)
				DrawCurrentTotalRow(T("feature.screen_space_physical_particles.render_stale_references", "Stale render references"), Count(particleDiagnostics.renderStaleReferences), kUnavailableValue);
			if (particleDiagnostics.renderBinOverflows != 0)
				DrawCurrentTotalRow(T("feature.screen_space_physical_particles.render_bin_overflows", "Render-bin overflows"), Count(particleDiagnostics.renderBinOverflows), kUnavailableValue);
			ImGui::EndTable();
		}
		ImGui::TextDisabled(
			"%s",
			T("feature.screen_space_physical_particles.renderer_global_note", "Cull and overflow counters are global; the public snapshot exposes per-renderer visible counts only."));
		ImGui::TreePop();
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawPerformanceTimingsSection()
{
	if (TreeSection(
			T("feature.screen_space_physical_particles.performance_timings", "Performance timings"),
			T(
				"feature.screen_space_physical_particles.gpu_frame_timings_tooltip",
				"Exclusive GPU times for SSPP and the features that emit through it. Simulation includes fields, collision captures, emission, routing and synchronization. Drawing includes particle preparation and rendering. Both sum to the complete total; percentiles are computed from per-frame sums. Detailed profiling adds timestamp overhead. CPU columns measure work time across game and render threads. Coating shading inside the game's material passes is shared with those passes."))) {
		bool anyTiming = false;
		static std::vector<Profiler::TimerResult> timingStatistics;
		static Profiler::TimerResult totalTiming;
		static Profiler::TimerResult simulationTiming, renderingTiming;
		static double nextTimingRefresh{};
		static std::vector<std::string> componentPrefixes;
		if (globals::profiler && ImGui::GetTime() >= nextTimingRefresh) {
			timingStatistics = globals::profiler->GetStatistics();
			componentPrefixes = ScreenSpacePhysicalParticles::ComponentTimerPrefixes();
			const std::vector<std::string_view> prefixes(componentPrefixes.begin(), componentPrefixes.end());
			totalTiming = AggregateTimings(timingStatistics, prefixes);
			constexpr std::array<std::string_view, 1> drawing{ "SSPP::Rendering::" };
			simulationTiming = AggregateTimings(timingStatistics, prefixes, drawing);
			renderingTiming = AggregateTimings(timingStatistics, drawing);
			nextTimingRefresh = ImGui::GetTime() + 0.5;
		}
		if (globals::profiler && globals::profiler->GetSlotRefusals())
			ImGui::TextWrapped(T("feature.screen_space_physical_particles.timing_overflow", "Timing capacity exceeded: %u scopes omitted; totals may be incomplete."), globals::profiler->GetSlotRefusals());
		if (ImGui::BeginTable(
				"SSPPGPUTimings",
				6,
				ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH |
					ImGuiTableFlags_RowBg)) {
			ImGui::TableSetupColumn(
				T("feature.screen_space_physical_particles.pass", "Pass"),
				ImGuiTableColumnFlags_WidthStretch,
				2.0F);
			ImGui::TableSetupColumn(
				T("feature.screen_space_physical_particles.gpu_current_ms", "GPU ms"),
				ImGuiTableColumnFlags_WidthStretch,
				0.7F);
			ImGui::TableSetupColumn(
				T("feature.screen_space_physical_particles.gpu_average_ms", "GPU avg"),
				ImGuiTableColumnFlags_WidthStretch,
				0.7F);
			ImGui::TableSetupColumn(
				T("feature.screen_space_physical_particles.gpu_p95_ms", "GPU P95"),
				ImGuiTableColumnFlags_WidthStretch,
				0.7F);
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.cpu_average_ms", "CPU avg"), ImGuiTableColumnFlags_WidthStretch, 0.7F);
			ImGui::TableSetupColumn(T("feature.screen_space_physical_particles.cpu_p95_ms", "CPU P95"), ImGuiTableColumnFlags_WidthStretch, 0.7F);
			ImGui::TableHeadersRow();

			if (globals::profiler) {
				const auto summaryRow = [](const char* label, const Profiler::TimerResult& timing) {
					if (!timing.valid)
						return;
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					ImGui::TextUnformatted(label);
					ImGui::TableSetColumnIndex(1);
					ImGui::Text("%.3f", timing.gpuTimeMs);
					ImGui::TableSetColumnIndex(2);
					ImGui::Text("%.3f", timing.avgMs);
					ImGui::TableSetColumnIndex(3);
					ImGui::Text("%.3f", timing.p95Ms);
					ImGui::TableSetColumnIndex(4);
					ImGui::Text("%.3f", timing.cpuAvgMs);
					ImGui::TableSetColumnIndex(5);
					ImGui::Text("%.3f", timing.cpuP95Ms);
				};
				summaryRow(T("feature.screen_space_physical_particles.timing_total", "Total SSPP + components"), totalTiming);
				summaryRow(T("feature.screen_space_physical_particles.timing_simulation", "Simulation + synchronization"), simulationTiming);
				summaryRow(T("feature.screen_space_physical_particles.timing_rendering", "Particle drawing"), renderingTiming);
				for (const auto& timing : timingStatistics) {
					const std::string_view name = timing.name;
					if (!timing.valid || std::ranges::none_of(componentPrefixes, [&](const std::string& prefix) { return name.starts_with(prefix); }))
						continue;
					anyTiming = true;
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					ImGui::TextWrapped("%s", timing.name.c_str());
					ImGui::TableSetColumnIndex(1);
					ImGui::Text("%.3f", timing.activeGpu ? timing.gpuTimeMs : 0.0F);
					ImGui::TableSetColumnIndex(2);
					ImGui::Text("%.3f", timing.avgMs);
					ImGui::TableSetColumnIndex(3);
					ImGui::Text("%.3f", timing.p95Ms);
					ImGui::TableSetColumnIndex(4);
					ImGui::Text("%.3f", timing.cpuAvgMs);
					ImGui::TableSetColumnIndex(5);
					ImGui::Text("%.3f", timing.cpuP95Ms);
				}
			}

			if (!anyTiming) {
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextDisabled(
					"%s",
					T(
						"feature.screen_space_physical_particles.timings_warming_up",
						"Timing history is warming up"));
			}
			ImGui::EndTable();
		}
		ImGui::TreePop();
	}
}

void ScreenSpacePhysicalParticlesFeature::DrawCollisionCapturesPage()
{
	DrawCollisionCaptureControls();
	DrawCollisionPreviews();
}

void ScreenSpacePhysicalParticlesFeature::DrawCollisionCaptureControls()
{
	auto& heightField = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
	if (ImGui::BeginTable("CaptureControls", 3, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_RowBg)) {
		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.ui.capture", "Capture"));
		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.ui.resolution", "Resolution"));
		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.ui.update_trigger", "Update trigger"));

		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.ui.radial", "Radial"));
		ImGui::TableNextColumn();
		ImGui::SetNextItemWidth(-FLT_MIN);
		ImGui::SliderInt("##RadialResolution", &settings.radialDepthResolution, ScreenSpacePhysicalParticles::SettingsLimits::kRadialResolutionMin, ScreenSpacePhysicalParticles::SettingsLimits::kRadialResolutionMax, "%d px", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.screen_space_physical_particles.ui.pixels_per_cubemap_face_resolves_loaded_static_surfaces_in_all_six_directions", "Pixels per cubemap face."));
		ImGui::TableNextColumn();
		ImGui::SetNextItemWidth(-FLT_MIN);
		ImGui::SliderInt("##RadialRefresh", &settings.radialDepthRefreshFrames, ScreenSpacePhysicalParticles::SettingsLimits::kRadialRefreshMin, ScreenSpacePhysicalParticles::SettingsLimits::kRadialRefreshMax, "%d frames", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.screen_space_physical_particles.ui.frames_between_cubemap_captures_stored_surfaces_retain_their_capture_origin", "Frames between radial captures."));

		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.ui.ground_roof", "Ground / roof"));
		ImGui::TableNextColumn();
		ImGui::SetNextItemWidth(-FLT_MIN);
		ImGui::SliderInt("##HeightResolution", &settings.orthographicResolution, ScreenSpacePhysicalParticles::SettingsLimits::kHeightResolutionMin, ScreenSpacePhysicalParticles::SettingsLimits::kHeightResolutionMax, "%d px", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.screen_space_physical_particles.ui.four_world_units_per_texel_resolution_also_sets_coverage_water_keeps_its_separate_3x3", "Four world units per texel. Higher resolution increases coverage."));
		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.ui.player_movement", "Player movement"));
		Util::AddTooltip(T("feature.screen_space_physical_particles.ui.height_movement_capture", "Horizontal movement updates exposed strips. Height or scene changes trigger a full capture."));

		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.water", "Water"));
		ImGui::TableNextColumn();
		ImGui::Text("%u px", heightField.WaterDimension());
		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.ui.cell_change", "Cell change"));
		ImGui::EndTable();
	}
	UI::SliderFloat(T("feature.screen_space_physical_particles.ui.radial_capture_radius", "Radial capture radius"), &settings.radialDepthRange, ScreenSpacePhysicalParticles::SettingsLimits::kRadialRangeMin, ScreenSpacePhysicalParticles::SettingsLimits::kRadialRangeMax,
		"%.0f units", ImGuiSliderFlags_AlwaysClamp);
	Util::AddTooltip(T("feature.screen_space_physical_particles.ui.world_space_radius_around_the_capture_camera_only_loaded_geometry_is_available", "Capture radius in world units."));

	UI::SliderFloat(T("feature.screen_space_physical_particles.ui.pause_captures_above_speed", "Pause captures above speed"), &settings.capturePauseSpeed, 0.0F, ScreenSpacePhysicalParticles::SettingsLimits::kCapturePauseSpeedMax,
		"%.0f units/s", ImGuiSliderFlags_AlwaysClamp);
	Util::AddTooltip(T("feature.screen_space_physical_particles.ui.zero_disables_the_limit_snapshots_stay_world_anchored_while_paused_captures_resume_af", "Zero disables the speed limit. Captures resume after 0.25 seconds below it."));
	ImGui::TextWrapped(T("feature.screen_space_physical_particles.ui.travel_0f_units_s_s", "Travel: %.0f units/s | %s"), captureTravelSpeed, capturePaused ? T("feature.screen_space_physical_particles.ui.paused", "Paused") : T("feature.screen_space_physical_particles.ui.active", "Active"));
}

void ScreenSpacePhysicalParticlesFeature::DrawCollisionPreviews()
{
	auto& heightField = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
	auto& radialDepth = ScreenSpacePhysicalParticles::RadialDepthCubemap::GetSingleton();
	const auto readyText = [](bool a_ready) {
		return a_ready ?
		           T("feature.screen_space_physical_particles.ready", "Ready") :
		           T("feature.screen_space_physical_particles.not_ready", "Not ready");
	};
	const float previewHeight = std::max(1.0F, (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5F);
	const auto drawPreview = [&](
								 ID3D11ShaderResourceView* a_srv,
								 float a_aspectRatio,
								 const DebugPreviewMarker* a_marker) {
		if (!a_srv) {
			ImGui::TextDisabled(
				"%s",
				T("feature.screen_space_physical_particles.preview_unavailable", "Preview unavailable"));
			return;
		}
		const float width = previewHeight * a_aspectRatio;
		ImGui::Image(a_srv, { width, width / std::max(a_aspectRatio, 0.01F) });
		if (a_marker)
			DrawDebugPreviewMarker(*a_marker);
	};
	const auto drawCard = [&](const char* a_id,
							  const char* a_title,
							  const std::string& a_status,
							  ID3D11ShaderResourceView* a_srv,
							  float a_aspectRatio,
							  const DebugPreviewMarker* a_marker) {
		ImGui::PushID(a_id);
		ImGui::TextWrapped("%s", a_title);
		Util::AddTooltip(a_status.c_str());
		drawPreview(a_srv, a_aspectRatio, a_marker);
		if (a_srv && std::string_view(a_id) == "RadialDepth") {
			const auto min = ImGui::GetItemRectMin();
			const auto max = ImGui::GetItemRectMax();
			const ImVec2 tile{ (max.x - min.x) / 4.0F, (max.y - min.y) / 3.0F };
			constexpr const char* labels[]{ "-X", "+Z", "+X", "-Z", "+Y", "-Y" };
			constexpr int columns[]{ 0, 1, 2, 3, 1, 1 };
			constexpr int rows[]{ 1, 1, 1, 1, 0, 2 };
			for (int i = 0; i < 6; ++i) {
				const ImVec2 p{ min.x + columns[i] * tile.x + 4.0F, min.y + rows[i] * tile.y + 4.0F };
				ImGui::GetWindowDrawList()->AddText({ p.x + 1, p.y + 1 }, kFaceLabelShadowColor, labels[i]);
				ImGui::GetWindowDrawList()->AddText(p, kFaceLabelColor, labels[i]);
			}
		}
		ImGui::PopID();
	};

	const auto center = heightField.Center();
	const auto* player = globals::game::player;
	const auto playerPosition = player ? player->GetPosition() : RE::NiPoint3{};
	const float playerYaw = player ? player->GetAngleZ() : 0.0F;
	const float playerFacingX = std::sin(playerYaw);
	const float playerFacingY = std::cos(playerYaw);
	const auto makeWorldMarker = [&](float2 a_center, float a_halfExtent) {
		DebugPreviewMarker result{};
		if (!player || !std::isfinite(a_halfExtent) || a_halfExtent <= 0.0F ||
			!std::isfinite(playerPosition.x) || !std::isfinite(playerPosition.y) ||
			!std::isfinite(playerFacingX) || !std::isfinite(playerFacingY)) {
			return result;
		}
		const float extent = a_halfExtent * 2.0F;
		result.uv = {
			0.5F + (playerPosition.x - a_center.x) / extent,
			0.5F - (playerPosition.y - a_center.y) / extent
		};
		result.directionUV = { playerFacingX / extent, -playerFacingY / extent };
		result.visible = true;
		return result;
	};
	const auto solidMarker = makeWorldMarker(center, heightField.HalfExtent());
	const auto waterMarker = makeWorldMarker(heightField.WaterCenter(), heightField.WaterHalfExtent());

	const auto heightStatus = fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.x_xy_0f_0f_0f_top_z_0f", "{} | {}x{} | {}: {}/{} | XY ({:.0f}, {:.0f}) +/-{:.0f} | top Z {:.0f}")),
		readyText(heightField.Ready()),
		heightField.Dimension(),
		heightField.Dimension(),
		T("feature.screen_space_physical_particles.terrain_static", "terrain/static"),
		heightField.CapturedTerrainCount(),
		heightField.CapturedStaticCount(),
		center.x,
		center.y,
		heightField.HalfExtent(),
		heightField.TopZ());
	const auto waterHeightRange = std::abs(
		heightField.CapturedWaterMaximumHeight() - heightField.CapturedWaterMinimumHeight());
	const auto waterHeightDetail = heightField.WaterReady() && waterHeightRange < 0.5F ?
	                                   fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.flat_z_0f", "flat Z: {:.0f}")), heightField.CapturedWaterMinimumHeight()) :
	                                   fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.z_0f_0f", "Z: {:.0f}..{:.0f}")),
										   heightField.CapturedWaterMinimumHeight(),
										   heightField.CapturedWaterMaximumHeight());
	const auto waterHeightStatus = std::format(
		"{} | {}x{} | {}: {} | {} | ({:.0f}, {:.0f}) +/-{:.0f}",
		readyText(heightField.WaterReady()),
		heightField.WaterDimension(),
		heightField.WaterDimension(),
		T("feature.screen_space_physical_particles.surfaces", "surfaces"),
		heightField.CapturedWaterSurfaceCount(),
		waterHeightDetail,
		heightField.WaterCenter().x,
		heightField.WaterCenter().y,
		heightField.WaterHalfExtent());
	const auto sceneStatus = fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.x_x6_radius_0f_origin_0f_0f_0f", "{} | {}x{}x6 | radius {:.0f} | origin ({:.0f}, {:.0f}, {:.0f}) | {}: {}/{}")),
		readyText(radialDepth.Ready()),
		radialDepth.Dimension(), radialDepth.Dimension(), radialDepth.Range(),
		radialDepth.Origin().x, radialDepth.Origin().y, radialDepth.Origin().z,
		T("feature.screen_space_physical_particles.terrain_static", "terrain/static"),
		radialDepth.CapturedTerrainCount(),
		radialDepth.CapturedStaticCount());
	const auto overheadStatus = fmt::format(fmt::runtime(T("feature.screen_space_physical_particles.ui.x_uppermost_surface_top_z_0f", "{} | {}x{} | uppermost surface | top Z {:.0f}")),
		readyText(heightField.Ready()), heightField.Dimension(), heightField.Dimension(), heightField.OcclusionTopZ());

	ImGui::SeparatorText(T("feature.screen_space_physical_particles.ui.collision_previews", "Collision previews"));
	ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, { ImGui::GetStyle().ItemSpacing.x * 0.5F, 0.0F });
	if (ImGui::BeginTable("HeightPreviews", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX)) {
		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.ui.ground_height", "Ground height"));
		Util::AddTooltip(heightStatus.c_str());
		ImGui::TableNextColumn();
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.ui.overhead_height", "Overhead height"));
		Util::AddTooltip(overheadStatus.c_str());
		ImGui::TableNextColumn();
		drawPreview(heightField.DebugSRV(), 1, &solidMarker);
		ImGui::TableNextColumn();
		drawPreview(heightField.OcclusionDebugSRV(), 1, &solidMarker);
		ImGui::EndTable();
	}
	ImGui::PopStyleVar();
	ImGui::Spacing();
	drawCard("WaterHeightField", T("feature.screen_space_physical_particles.ui.water_collision_height", "Water collision height"), waterHeightStatus, heightField.WaterDebugSRV(), 1, &waterMarker);
	ImGui::Spacing();
	drawCard("RadialDepth", T("feature.screen_space_physical_particles.ui.radial_depth_cubemap", "Radial depth cubemap"), sceneStatus, radialDepth.DebugSRV(), 4.0F / 3.0F, nullptr);

	ImGui::TextDisabled(
		"%s",
		T(
			"feature.screen_space_physical_particles.world_debug_orientation",
			"Top-down maps: +Y up, +X right. The yellow arrow marks the player."));
}

void ScreenSpacePhysicalParticlesFeature::LoadSettings(json& a_json)
{
	SetEnabled(a_json.value("Enabled", settings.enabled));
	auto& native = ScreenSpacePhysicalParticles::NativeParticles::GetSingleton();
	native.SetEnabled(a_json.value("ImportNativeParticles", false));
	native.SetLifetimeMultiplier(a_json.value("NativeParticleLifetimeMultiplier", 1.0F));
	ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().SetEnabled(a_json.value("VolumetricCampfireSmoke", false));
	ScreenSpacePhysicalParticles::FlameCards::GetSingleton().SetEnabled(a_json.value("StandingFlames", false));
	settings.actorCoatingCount = std::clamp(a_json.value("ActorCoatingCount", settings.actorCoatingCount), 1, SSPP_RESIDENT_ACTORS);
	settings.actorCollisionCount = std::clamp(a_json.value("ActorCollisionCount", settings.actorCollisionCount), 1, std::min(settings.actorCoatingCount, SSPP_ACTOR_COLLISION_ACTORS));
	settings.actorCollisionRadius = std::clamp(a_json.value("ActorCollisionRadius", settings.actorCollisionRadius), ScreenSpacePhysicalParticles::SettingsLimits::kActorRadiusMin, ScreenSpacePhysicalParticles::SettingsLimits::kActorRadiusMax);
	settings.actorCoatingRadius = std::clamp(a_json.value("ActorCoatingRadius", settings.actorCoatingRadius), ScreenSpacePhysicalParticles::SettingsLimits::kActorRadiusMin, ScreenSpacePhysicalParticles::SettingsLimits::kActorRadiusMax);
	settings.detailedProfiling = a_json.value("DetailedProfiling", settings.detailedProfiling);
	settings.particleCapacity = std::clamp(
		a_json.value("ParticleCapacity", settings.particleCapacity),
		static_cast<int>(ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMinimumCapacity),
		static_cast<int>(ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaximumCapacity));
	settings.particleCapacity = static_cast<int>(std::bit_ceil(static_cast<std::uint32_t>(settings.particleCapacity)));
	particleCapacityDraft = settings.particleCapacity;

	const float emitterDistance = a_json.value("MaximumEmitterDistanceMeters", settings.maximumEmitterDistanceMeters);
	settings.maximumEmitterDistanceMeters = Util::ClampFinite(emitterDistance, 0.0F, ScreenSpacePhysicalParticles::SettingsLimits::kEmitterDistanceMax, 0.0F);
	settings.orthographicResolution = std::clamp(
		a_json.value("OrthographicResolution", settings.orthographicResolution), ScreenSpacePhysicalParticles::SettingsLimits::kHeightResolutionMin, ScreenSpacePhysicalParticles::SettingsLimits::kHeightResolutionMax);
	settings.capturePauseSpeed = std::clamp(
		a_json.value("CapturePauseSpeed", settings.capturePauseSpeed), 0.0F, ScreenSpacePhysicalParticles::SettingsLimits::kCapturePauseSpeedMax);
	settings.radialDepthResolution = std::clamp(a_json.value("RadialDepthResolution", settings.radialDepthResolution), ScreenSpacePhysicalParticles::SettingsLimits::kRadialResolutionMin, ScreenSpacePhysicalParticles::SettingsLimits::kRadialResolutionMax);
	settings.radialDepthRange = std::clamp(a_json.value("RadialDepthRange", settings.radialDepthRange), ScreenSpacePhysicalParticles::SettingsLimits::kRadialRangeMin, ScreenSpacePhysicalParticles::SettingsLimits::kRadialRangeMax);
	settings.radialDepthRefreshFrames = std::clamp(a_json.value("RadialDepthRefreshFrames", settings.radialDepthRefreshFrames), ScreenSpacePhysicalParticles::SettingsLimits::kRadialRefreshMin, ScreenSpacePhysicalParticles::SettingsLimits::kRadialRefreshMax);
	if (const auto fields = a_json.find("EnvironmentalFields"); fields != a_json.end() && fields->is_object())
		ScreenSpacePhysicalParticles::EnvironmentalFields::GetSingleton().LoadSettings(*fields);
}

void ScreenSpacePhysicalParticlesFeature::SaveSettings(json& a_json)
{
	a_json = {
		{ "Enabled", settings.enabled },
		{ "ImportNativeParticles", ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().Enabled() },
		{ "NativeParticleLifetimeMultiplier", ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().LifetimeMultiplier() },
		{ "VolumetricCampfireSmoke", ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().Enabled() },
		{ "StandingFlames", ScreenSpacePhysicalParticles::FlameCards::GetSingleton().Enabled() },
		{ "ParticleCapacity", settings.particleCapacity },
		{ "MaximumEmitterDistanceMeters", settings.maximumEmitterDistanceMeters },
		{ "DetailedProfiling", settings.detailedProfiling },
		{ "ActorCoatingCount", settings.actorCoatingCount },
		{ "ActorCollisionCount", settings.actorCollisionCount },
		{ "ActorCollisionRadius", settings.actorCollisionRadius },
		{ "ActorCoatingRadius", settings.actorCoatingRadius },
		{ "CapturePauseSpeed", settings.capturePauseSpeed },
		{ "OrthographicResolution", settings.orthographicResolution },
		{ "RadialDepthResolution", settings.radialDepthResolution },
		{ "RadialDepthRange", settings.radialDepthRange },
		{ "RadialDepthRefreshFrames", settings.radialDepthRefreshFrames },
		{ "EnvironmentalFields", ScreenSpacePhysicalParticles::EnvironmentalFields::GetSingleton().SaveSettings() }
	};
}

void ScreenSpacePhysicalParticlesFeature::RestoreDefaultSettings()
{
	ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().SetEnabled(false);
	ScreenSpacePhysicalParticles::NativeParticles::GetSingleton().SetLifetimeMultiplier(1.0F);
	ScreenSpacePhysicalParticles::SmokeVolumes::GetSingleton().SetEnabled(false);
	ScreenSpacePhysicalParticles::FlameCards::GetSingleton().SetEnabled(false);
	settings = {};
	SetEnabled(settings.enabled);
	ScreenSpacePhysicalParticles::EnvironmentalFields::GetSingleton().RestoreDefaults();
	particleCapacityDraft = settings.particleCapacity;
	debugBurstRejected = false;
}
