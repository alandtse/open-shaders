#include "DX12Control.h"
#include "../LightLimitFix/ShadowCasterManager.h"
#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightingFeature.h"
#include "DX12NativeScene.h"
#include "DX12Resources.h"
#include "DX12TaskScheduler.h"
#include "Globals.h"
#include "GraphicsBackend.h"
#include "State.h"
#include "Utils/ActiveClusteredLighting.h"
#include "Utils/DevBenchUx.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#include <array>
#include <atomic>
#include <cassert>
#include <d3d12.h>
#include <dxgi1_2.h>

namespace
{
	winrt::com_ptr<ID3D12Device> RequireRayTracing(IDXGIAdapter* adapter)
	{
		winrt::com_ptr<ID3D12Device> device;
		DX::ThrowIfFailed(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.put())));
		D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
		DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options)));
		if (options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
			throw std::runtime_error("the game's adapter has no DXR tier 1.1");
		return device;
	}

	winrt::com_ptr<IDXGIAdapter> GameAdapter()
	{
		winrt::com_ptr<IDXGIDevice> dxgiDevice;
		DX::ThrowIfFailed(globals::d3d::device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put())));
		winrt::com_ptr<IDXGIAdapter> adapter;
		DX::ThrowIfFailed(dxgiDevice->GetAdapter(adapter.put()));
		return adapter;
	}

	void RequireNativeShaders()
	{
		for (const auto* name : { "BuildLightClusters.dxil", "BuildStaticLightGuide.dxil", "CharacterSkinning.dxil", DX12Native::HardShadowBytecode(), DX12Native::SoftShadowBytecode() }) {
			std::error_code ec;
			if (!std::filesystem::is_regular_file(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / name, ec))
				throw std::runtime_error(std::format("missing native shader {}", name));
		}
	}

	bool HasRayTracing(IDXGIAdapter1* adapter)
	{
		DXGI_ADAPTER_DESC1 desc{};
		if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
			return false;
		try {
			return RequireRayTracing(adapter) != nullptr;
		} catch (const std::exception&) {
			return false;
		}
	}

	// SKSEVR loads plugins inside DllMain, where DXGI refuses to run, so a refusal leaves the answer to SetupResources.
	void RequireAnyRayTracingAdapter()
	{
		winrt::com_ptr<IDXGIFactory1> factory;
		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))))
			return;
		for (UINT index = 0;; ++index) {
			winrt::com_ptr<IDXGIAdapter1> adapter;
			if (FAILED(factory->EnumAdapters1(index, adapter.put())))
				throw std::runtime_error("no graphics card has DXR tier 1.1");
			if (HasRayTracing(adapter.get()))
				return;
		}
	}
}

struct DX12Control::Services
{
	NativeLLF::LightingFeature lighting;
	DX12Resources resources;
	DX12NativeScene scene;
};

DX12Control::DX12Control() = default;

DX12Control::~DX12Control()
{
	// The services wait for worker jobs, which Windows ends before static destructors run.
	(void)services.release();
}

DX12Resources& DX12Control::Resources()
{
	assert(services);
	return services->resources;
}

DX12NativeScene& DX12Control::Scene()
{
	assert(services);
	return services->scene;
}

NativeLLF::LightingFeature& DX12Control::Lighting()
{
	assert(services);
	return services->lighting;
}

namespace globals::features
{
	DX12Resources& dx12Resources() { return dx12Control.Resources(); }
	DX12NativeScene& dx12NativeScene() { return dx12Control.Scene(); }
}

bool DX12Control::HasAnyPendingRestart() const
{
	return globals::state && (!globals::state->IsFeatureDisabled("DX12") != UsesNativeLLF());
}

std::span<const Feature::FeatureReplacement> DX12Control::GetFeatureReplacements() const
{
	static const std::array replacements{
		FeatureReplacement{ "LightLimitFix", []() -> const char* { return T("menu.dx12.master.llf_replaced", "NativeLLF replaces Light Limit Fix for this session."); } }
	};
	return replacements;
}

bool DX12Control::HasRequestedFeatureReplacements() const
{
	return globals::state && !globals::state->IsFeatureDisabled("DX12");
}

void DX12Control::DrawUnloadedUI()
{
	DrawSimpleSettings();
	if (!failedLoadedMessage.empty())
		Feature::DrawUnloadedUI();
}

bool DX12Control::SupportsRayTracing()
{
	if (IsActive())
		return true;
	if (!rayTracingSupported) {
		try {
			RequireRayTracing(GameAdapter().get());
			rayTracingSupported = true;
		} catch (const std::exception& e) {
			logger::warn("[DX12] Native DX12 is unavailable: {}", e.what());
			rayTracingSupported = false;
		}
	}
	return *rayTracingSupported;
}

void DX12Control::DrawSimpleSettings()
{
	bool enabled = !globals::state->IsFeatureDisabled(GetShortName());
	const bool supported = SupportsRayTracing();
	if (!supported) {
		Util::Text::WrappedWarning("%s", T("menu.dx12.master.no_ray_tracing", "Native DX12 needs hardware ray tracing (DXR 1.1), which this graphics card, driver or Windows version does not offer."));
		if (UsesNativeLLF())
			Util::Text::WrappedWarning("%s", T("menu.dx12.master.no_lights_until_restart", "Fires, torches and other local lights stay dark until you restart the game."));
	}
	ImGui::BeginDisabled(!supported && !enabled);
	if (ImGui::Checkbox(T("menu.dx12.master.enable", "Enable native DX12 features (restart required)"), &enabled))
		globals::state->SetFeatureBootEnabled(GetShortName(), enabled);
	ImGui::EndDisabled();
	if (HasAnyPendingRestart())
		ImGui::TextDisabled(T("menu.dx12.master.restart_boot_state", "A game restart is required; DX12 Resources retains its boot state until then."));
	if (!IsActive())
		return;

	ImGui::SeparatorText(T("menu.dx12.budget.heading", "Dynamic workload budgeting"));
	bool changed = ImGui::Checkbox(T("menu.dx12.budget.enabled", "Enable dynamic budgeting"), &settings.Budget.enabled);
	ImGui::BeginDisabled(!settings.Budget.enabled);
	changed |= ImGui::SliderInt(T("menu.dx12.budget.target_fps", "Target pre-FG FPS"), &settings.Budget.targetFps, DX12::kMinTargetFps, DX12::kMaxTargetFps);
	ImGui::EndDisabled();
	if (changed)
		DX12::WorkloadBudget().Configure(settings.Budget);
	ImGui::SeparatorText(T("menu.dx12.lighting.heading", "Native Lighting"));
	Lighting().DrawSettings();
	ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
	Scene().DrawSettings();
}

void DX12Control::DrawSettings()
{
	if (!IsActive()) {
		DrawSimpleSettings();
		return;
	}
	const bool developerMode = globals::state && globals::state->IsDeveloperMode();
	if (!Util::BeginPillTabBar("##DX12Tabs"))
		return;
	if (Util::BeginPillTabItem(T("menu.dx12.tab.stats", "Stats"))) {
		Resources().DrawResourceStatus();
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.tab.settings", "Settings"))) {
		DrawSimpleSettings();
		Util::EndPillTabItem();
	}
	if (IsActive() && developerMode && Util::BeginPillTabItem(T("menu.dx12.tab.dev", "Dev"))) {
		const auto budget = DX12::WorkloadBudget().Snapshot();
		ImGui::SeparatorText(T("menu.dx12.budget.heading", "Dynamic workload budgeting"));
		ImGui::Text(T("menu.dx12.budget.fps_stats", "Pre-FG FPS %.1f / %d"), budget.fps, budget.settings.targetFps);
		ImGui::Text(T("menu.dx12.budget.stage_stats", "Workload stage %u / %u"), budget.stage, DX12::kMaximumWorkloadStage);
		ImGui::Text(T("menu.dx12.budget.pressure_stats", "Requested: %u | Applied pressure: %.2f"), budget.requestedStage, budget.appliedPressure);
		ImGui::Text(T("menu.dx12.budget.frame_time_stats", "Fast / slow frame time: %.2f / %.2f ms"), budget.fastMs, budget.slowMs);
		ImGui::Text(T("menu.dx12.budget.skip_stats", "Skipped light updates %llu / rigid updates %llu"),
			static_cast<unsigned long long>(budget.skippedLights), static_cast<unsigned long long>(budget.skippedMovers));
		if (const auto inventory = NativeLLF::Get().GetLatest())
			ImGui::Text(T("menu.dx12.budget.admission_stats", "Visual lights %u admitted / %u excluded / %u eligible"),
				static_cast<unsigned>(inventory->sources.size()), inventory->adaptiveExcluded, inventory->adaptiveEligible);
		for (size_t i = 0; i < DX12::kEngineWorkCount; ++i) {
			const auto& work = budget.engineWork[i];
			ImGui::Text(T("menu.dx12.budget.engine_work_stats", "%s: %llu admitted / %llu skipped"),
				DX12::kEngineWorkNames[i], static_cast<unsigned long long>(work.admitted), static_cast<unsigned long long>(work.skipped));
		}
		if (budget.settings.enabled && budget.stage == DX12::kMaximumWorkloadStage && budget.fps < budget.settings.targetFps * DX12::kOverloadFpsFraction)
			ImGui::TextDisabled("%s", T("menu.dx12.budget.minimum_fps", "Maximum workload reduction; target not reached."));
		ImGui::SeparatorText(T("menu.dx12.tab.resources", "Resources"));
		Resources().DrawSettings();
		Resources().DrawDevResourceStatus();
		Scene().DrawDevSettings();
		Util::EndPillTabItem();
	}
	Util::EndPillTabBar();
}

std::vector<std::pair<std::string_view, std::string_view>> DX12Control::GetShaderDefineOptions()
{
	return { { "NATIVE_LLF", "1" } };
}

std::vector<std::string_view> DX12Control::GetPixelOnlyShaderDefines()
{
	return { "NATIVE_LLF" };
}

std::string_view DX12Control::GetPixelShaderCacheSuffix(RE::BSShader::Type a_type)
{
	if (!loaded || !HasShaderDefine(a_type))
		return {};
	return a_type == RE::BSShader::Type::Lighting ? "-NativeLLF-Od" : "-NativeLLF";
}

void DX12Control::LoadSettings(json& input)
{
	const Settings defaults{};
	settings.Budget.enabled = input.value("DynamicBudget", defaults.Budget.enabled);
	settings.Budget.targetFps = std::clamp(input.value("TargetPreFGFPS", defaults.Budget.targetFps), DX12::kMinTargetFps, DX12::kMaxTargetFps);
	if (!loaded)
		return;
	auto native = input.value("NativeLLF", json::object());
	auto resources = input.value("Resources", json::object());
	auto scene = input.value("NativeScene", json::object());
	const auto current = session.load(std::memory_order_acquire);
	if (current == SessionState::Stopped)
		return;
	if (current == SessionState::Inactive) {
		RequireNativeShaders();
		RequireAnyRayTracingAdapter();
		auto candidate = std::make_unique<Services>();
		candidate->resources.LoadSettings(resources);
		candidate->scene.LoadSettings(scene);
		candidate->lighting.LoadSettings(native);
		DX12::WorkloadBudget().Configure(settings.Budget);
		ClusteredLighting::SelectNativeRenderer();
		services = std::move(candidate);
		session.store(SessionState::Active, std::memory_order_release);
	} else {
		DX12::WorkloadBudget().Configure(settings.Budget);
		Lighting().LoadSettings(native);
		Resources().LoadSettings(resources);
		Scene().LoadSettings(scene);
	}
}

void DX12Control::SaveSettings(json& output)
{
	output = { { "DynamicBudget", settings.Budget.enabled },
		{ "TargetPreFGFPS", settings.Budget.targetFps } };
	NativeLLF::LightingFeature::SaveSettings(output["NativeLLF"], services ? &services->lighting : nullptr);
	DX12Resources::SaveSettings(output["Resources"], services ? &services->resources : nullptr);
	DX12NativeScene::SaveSettings(output["NativeScene"], services ? &services->scene : nullptr);
}

void DX12Control::RestoreDefaultSettings()
{
	json defaults = json::object();
	LoadSettings(defaults);
}

void DX12Control::OnRuntimeDisabled()
{
	auto expected = SessionState::Active;
	if (!session.compare_exchange_strong(expected, SessionState::Stopped, std::memory_order_acq_rel))
		return;
	NativeLLF::Get().Reset();
	Scene().OnRuntimeDisabled();
	Resources().OnRuntimeDisabled();
	DX12::ShutdownTaskScheduler();
}

void DX12Control::OnGameWindowClose()
{
	DX12::ShutdownTaskScheduler();
}

json DX12Control::GetDiagnostics()
{
	return UsesNativeLLF() ? LightAttach::GetDiagnostics() : json::object();
}

void DX12Control::RegisterUxActions()
{
	if (!IsActive())
		return;
	FEATURE_QUERY("status", "Native shadow pipeline readiness, grid and published TLAS counts. Params: none.",
		[](const Feature*, const json&) -> json { return globals::features::dx12NativeScene().GetStatus(); });
	FEATURE_QUERY("inventory", "Returns the current native light inventory counts and frame. Params: none.",
		([](const Feature*, const json&) {
			const auto snapshot = NativeLLF::Get().GetLatest();
			if (!snapshot)
				return json::object();
			auto status = NativeLLF::InventoryStatus(*snapshot);
			status["lights"] = snapshot->sources.size();
			status["particles"] = snapshot->particleCount;
			status["backgroundGroupingPublications"] = snapshot->backgroundGroupingPublications;
			return status;
		}));
}

void DX12Control::PostPostLoad()
{
	if (!IsActive())
		return;
	ShadowCasterManager::InstallEngineShadowGuards();
	Lighting().PostPostLoad();
	// Skipping is only safe while native lighting runs, so a stopped session updates every light again.
	LightAttach::Install([] { auto& control = globals::features::dx12Control; return control.IsActive() ? control.Lighting().LightRefreshFrames() : 0u; });
	Scene().PostPostLoad();
}

void DX12Control::DataLoaded()
{
	if (!IsActive())
		return;
	Lighting().DataLoaded();
	Resources().DataLoaded();
}

void DX12Control::SetupResources()
{
	if (!UsesNativeLLF())
		return;
	try {
		GraphicsBackend::AdoptSharedDevice(RequireRayTracing(GameAdapter().get()));
	} catch (const std::exception& e) {
		logger::error("[DX12] Native DX12 cannot run, so local lights stay dark until a restart turns it off: {}", e.what());
		globals::state->SetFeatureBootEnabled(GetShortName(), false);
		OnRuntimeDisabled();
		rayTracingSupported = false;
	}
	Lighting().SetupResources();
}

void DX12Control::OnPreShadowMapsComplete()
{
	if (UsesNativeLLF())
		Scene().DispatchNativeVisibility();
}

void DX12Control::OnWorldCameraBuilt(RE::BSGraphics::CameraStateData& a_entry, bool a_jitter)
{
	if (!UsesNativeLLF())
		return;
	if (auto entry = DX12Native::ReadCameraStateEntry(a_entry, a_jitter))
		Scene().OnWorldCameraBuilt(*entry, a_jitter);
}

void DX12Control::OnWorldCameraPublished()
{
	if (UsesNativeLLF())
		Scene().OnWorldCameraPublished();
}

void DX12Control::OnFrameJitterReady()
{
	if (UsesNativeLLF())
		Scene().OnFrameJitterReady();
}

void DX12Control::Prepass()
{
	if (UsesNativeLLF())
		Lighting().Prepass();
}

void DX12Control::Reset()
{
	if (!UsesNativeLLF())
		return;
	Lighting().Reset();
	if (IsActive())
		Resources().Reset();
}

void DX12Control::PreShadowMaps()
{
	if (!UsesNativeLLF())
		return;
	Lighting().PreShadowMaps();
	if (IsActive()) {
		Resources().PreShadowMaps();
		Scene().PreShadowMaps();
	}
}

bool DX12Control::ShouldSkipRenderPass(const RE::BSRenderPass* pass)
{
	if (!pass || !Util::IsShadowMapPass())
		return false;
	if (ShadowCasterManager::RejectCyclicPassChain(pass) || ShadowCasterManager::EngineShadowResetPending())
		return true;
	const bool freed = Util::IsRenderPassFreed(pass, Util::PassCheck::AttachedGeometry);
	if (freed) {
		static std::atomic<uint32_t> skipped{ 0 };
		if (const auto count = skipped.fetch_add(1, std::memory_order_relaxed) + 1; count <= 3 || count % 1000 == 0)
			logger::warn("[DX12] Skipped a shadow draw with freed geometry (total {})", count);
	}
	return freed;
}

std::function<void()> DX12Control::OnRenderPassBegin(const RE::BSRenderPass* pass)
{
	return IsActive() ? Scene().OnRenderPassBegin(pass) : nullptr;
}

void DX12Control::OnOpaqueRasterReady()
{
	if (IsActive())
		Scene().OnOpaqueRasterReady();
}

void DX12Control::OnLoadingMenuEvent(bool opening)
{
	if (!IsActive())
		return;
	Resources().OnLoadingMenuEvent(opening);
	Scene().OnLoadingMenuEvent(opening);
}

void DX12Control::OnSceneTransitionReset(bool opening)
{
	if (!UsesNativeLLF())
		return;
	if (opening)
		ShadowCasterManager::InvalidateEngineShadowBatches();
	Lighting().OnSceneTransitionReset(opening);
	if (IsActive()) {
		Resources().OnSceneTransitionReset(opening);
		Scene().OnSceneTransitionReset(opening);
	}
}

void DX12Control::DrawOverlay()
{
	if (IsActive())
		Scene().DrawOverlay();
}

bool DX12Control::IsOverlayVisible() const
{
	return IsActive() && services->scene.IsOverlayVisible();
}
