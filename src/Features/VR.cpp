#include "VR.h"
#include "Menu.h"
#include "RE/B/BSOpenVR.h"
#include "RE/M/MapMenu.h"
#include "RE/M/MenuOpenCloseEvent.h"
#include "RE/P/PlayerCharacter.h"
#include "ReverseZ.h"
#include "ScreenSpaceGI.h"
#include "Upscaling.h"
#include "VR/OpenVRDetection.h"

#include "State.h"
#include "Utils/D3D.h"
#include "Utils/VRUtils.h"

#include <cstddef>
#include <d3d11.h>
#include <imgui_impl_dx11.h>
#include <openvr.h>

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VR::Settings,
	EnableDepthBufferCullingInterior,
	EnableDepthBufferCullingExterior,
	MinOccludeeBoxExtent,
	mouseDeadzone,
	FitMenuToDesktop,
	VROverlayOpenKeys,
	VROverlayCloseKeys,
	EnableStereoBlend,
	StereoBlendDepthSigma,
	StereoBlendMaxFactor,
	StereoBlendColorThreshold,
	ReprojectDebugMode,
	EnableSSRFoveation,
	EnableSSRFoveationHardCutoff)

//=============================================================================
// FEATURE BASE CLASS OVERRIDES
//=============================================================================

void VR::LoadSettings(json& o_json)
{
	settings = o_json.get<Settings>();
	settings.ClampToValidRanges();
	auto& nearClip = dynamicNearClip.settings;
	const auto loadBool = [&](std::string_view key, bool& value) {
		const auto entry = o_json.find(key);
		if (entry != o_json.end() && entry->is_boolean())
			value = entry->get<bool>();
	};
	const auto loadFloat = [&](std::string_view key, float& value) {
		const auto entry = o_json.find(key);
		if (entry != o_json.end() && entry->is_number())
			value = entry->get<float>();
	};
	loadBool("DynamicNearClip", nearClip.DynamicNearClip);
	loadFloat("NormalNearClip", nearClip.NormalNearClip);
	loadFloat("MinimumNearClip", nearClip.MinimumNearClip);
	loadFloat("NearDistanceScale", nearClip.NearDistanceScale);
	loadFloat("RestoreSpeed", nearClip.RestoreSpeed);
	loadBool("DynamicNearClipReadout", nearClip.DynamicNearClipReadout);
	nearClip.ClampNearClipSettings();
	if (o_json.contains("StereoOptimizations")) {
		json stereoOptJson = o_json["StereoOptimizations"];
		stereoOpt.LoadSettings(stereoOptJson);
	}
}

void VR::SaveSettings(json& o_json)
{
	o_json = settings;
	const auto& nearClip = dynamicNearClip.settings;
	o_json["DynamicNearClip"] = nearClip.DynamicNearClip;
	o_json["NormalNearClip"] = nearClip.NormalNearClip;
	o_json["MinimumNearClip"] = nearClip.MinimumNearClip;
	o_json["NearDistanceScale"] = nearClip.NearDistanceScale;
	o_json["RestoreSpeed"] = nearClip.RestoreSpeed;
	o_json["DynamicNearClipReadout"] = nearClip.DynamicNearClipReadout;
	{
		json stereoOptJson;
		stereoOpt.SaveSettings(stereoOptJson);
		o_json["StereoOptimizations"] = stereoOptJson;
	}
}

json VR::GetDiagnostics()
{
	return stereoOpt.GetDiagnostics();
}

void VR::RestoreDefaultSettings()
{
	settings = {};
	dynamicNearClip.settings = {};
	stereoOpt.RestoreDefaultSettings();
}

std::vector<FeatureConstraints::Constraint> VR::GetActiveConstraints() const
{
	if (!dynamicNearClip.CanRun())
		return {};
	return { { { "Engine", "bFogEnabled:Weather" }, false,
		T("feature.vr.near_clip.fog_constraint_reason", "Dynamic Near Clip disables vanilla fog so its depth probe is not confused by nearby fog geometry. Enable Exponential Height Fog for atmospheric fog instead."),
		false } };
}

void VR::SetupResources()
{
	dynamicNearClip.SetupResources();
	CompileStereoBlendShaders();

	auto renderer = globals::game::renderer;
	auto mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC mainDesc;
	mainTex.texture->GetDesc(Util::AsW32(&mainDesc));
	mainDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	mainDesc.MiscFlags = 0;
	stereoBlendCopyTex = eastl::make_unique<Texture2D>(mainDesc, "VR::StereoBlendCopyTex");
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = mainDesc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
	};
	stereoBlendCopyTex->CreateSRV(srvDesc);
	stereoBlendCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<StereoBlendCB>(), "VR::StereoBlendCB");

	// stereoMode is restart-gated, so a consumer enabled after boot falls back to its own
	// check until the next restart.
	bool needsClassification = stereoOpt.settings.stereoMode != VRStereoOptimizations::StereoMode::Off ||
	                           (globals::features::screenSpaceGI.settings.Enabled && globals::features::screenSpaceGI.settings.UseStereoReproject);
	if (globals::game::isVR && needsClassification) {
		stereoOpt.SetupResources();
		stereoOpt.loaded = stereoOpt.GetModeTextureSRV() != nullptr;
	} else {
		stereoOpt.loaded = false;
	}

	DetectOpenVRInfo();

	if (openVRInfo.isAvailable) {
		logger::info("OpenVR DLL detected:");
		logger::info("  Path: {}", openVRInfo.dllPath);
		logger::info("  Version: {}", openVRInfo.version);
		logger::info("  Size: {} bytes", openVRInfo.fileSize);
		logger::info("  Modified: {}", openVRInfo.modificationTime);
		logger::info("  Runtime: {}", VRDetection::RuntimeTypeToString(openVRInfo.runtimeType));
		logger::info("  Interface probing: {}", openVRInfo.probingSucceeded ? "Passed" : "Failed");
		logger::info("    Overlay (IVROverlay_016): {}", openVRInfo.hasOverlayInterface ? "Yes" : "No");
		logger::info("    System (IVRSystem_017): {}", openVRInfo.hasSystemInterface ? "Yes" : "No");
		logger::info("    Compositor (IVRCompositor_021): {}", openVRInfo.hasCompositorInterface ? "Yes" : "No");
		logger::info("  Compatible: {}", openVRInfo.isCompatible ? "Yes" : "No");

		if (!openVRInfo.isCompatible) {
			if (globals::state->IsDeveloperMode()) {
				logger::info("OpenVR not natively compatible, but developer mode is active - VR menus enabled");
			} else {
				logger::warn("OpenVR version is incompatible. {} VR menus will be disabled for stability", Plugin::DISPLAY_NAME);
			}
		}
	} else {
		logger::info("OpenVR DLL not available in current process");
	}
}

void VR::PostPostLoad()
{
	dynamicNearClip.Install();
	stereoOpt.LatchBootSnapshot();

	gDepthBufferCulling = &RE::BSGraphics::Renderer::GetVRDepthBufferCullingEnabled();
	gMinOccludeeBoxExtent = &RE::BSGraphics::Renderer::GetVRMinOccludeeBoxExtent();

	// Migration: Fix legacy overlay keybinds
	if (settings.VROverlayCloseKeys.size() == 1) {
		auto& closeKey = settings.VROverlayCloseKeys[0];
		if (closeKey.GetDevice() == ControllerDevice::Keyboard && closeKey.GetKey() == 32) {
			settings.VROverlayCloseKeys[0] = InputCombo::Primary(32);
			logger::info("VR: Migrated VROverlayCloseKeys from Keyboard(32) to Primary(32)");
		}
	}
	if (settings.VROverlayOpenKeys.size() == 1) {
		auto& openKey = settings.VROverlayOpenKeys[0];
		if (openKey.GetDevice() == ControllerDevice::Keyboard && openKey.GetKey() == 32) {
			settings.VROverlayOpenKeys[0] = InputCombo::Secondary(32);
			logger::info("VR: Migrated VROverlayOpenKeys from Keyboard(32) to Secondary(32)");
		}
	}

	REL::safe_write(REL::RelocationID(0, 0, 69528).address() + REL::Relocate(0, 0, 0xD9) + 0x2, 0x148);
	REL::safe_write(REL::RelocationID(0, 0, 69528).address() + REL::Relocate(0, 0, 0xE5) + 0x2, 0x14C);
	REL::safe_write(REL::RelocationID(0, 0, 69528).address() + REL::Relocate(0, 0, 0xF1) + 0x2, 0x150);

	// Connect to ImGuiVRHelper here (kPostPostLoad): the helper has registered its
	// handshake listener by now, so this reaches it regardless of load order.
	ConnectHelper();
}

namespace
{
	class WorldMapOcclusionRestore final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		static void Register()
		{
			if (!globals::game::isVR || !globals::game::ui)
				return;

			const auto mapOcclusionWrite = REL::Offset(0x917EFF).address();
			if (!REL::verify_code(mapOcclusionWrite, REL::make_pattern<"F6 47 1C 40 0F 97 C1 48 8B 05 63 99 DD 02 88 88 C8 00 00 00">())) {
				logger::warn("VR: world map occlusion signature changed");
				return;
			}

			static WorldMapOcclusionRestore sink;
			globals::game::ui->AddEventSink(&sink);
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (event && !event->opening && event->menuName == RE::MapMenu::MENU_NAME) {
				static const REL::Relocation<std::byte**> occlusionShader{ REL::Offset(0x36F1870) };
				// MapMenu samples kOnStack before the UI removes it from the stack.
				if (auto* shader = *occlusionShader)
					shader[kOcclusionSuppressed] = std::byte{ 0 };
			}
			return RE::BSEventNotifyControl::kContinue;
		}

	private:
		static constexpr std::size_t kOcclusionSuppressed = 0xC8;
	};
}

void VR::DataLoaded()
{
	// Initialize occlusion culling based on user settings and current interior/exterior state.
	UpdateDepthBufferCulling();
	WorldMapOcclusionRestore::Register();

	if (gMinOccludeeBoxExtent) {
		*gMinOccludeeBoxExtent = settings.MinOccludeeBoxExtent;
	} else {
		logger::warn("VR::DataLoaded: gMinOccludeeBoxExtent is null, skipping assignment");
	}
}

void VR::EarlyPrepass()
{
	// Apply culling setting each prepass based on current interior/exterior state.
	UpdateDepthBufferCulling();
}

//=============================================================================
// DEPTH BUFFER CULLING
//=============================================================================

// Helper to centralize VR depth buffer culling logic, reducing duplication between DataLoaded, EarlyPrepass, and Settings UI.
void VR::UpdateDepthBufferCulling()
{
	if (!gDepthBufferCulling) {
		return;
	}

	const auto* tes = globals::game::tes;
	const bool inInterior = tes && tes->interiorCell != nullptr;
	const bool enabled = inInterior ? settings.EnableDepthBufferCullingInterior : settings.EnableDepthBufferCullingExterior;
	const bool desired = enabled && globals::features::reverseZ.AreOccluderShadersReady();

	const bool previous = *gDepthBufferCulling;
	*gDepthBufferCulling = desired;

	if (previous != desired) {
		logger::info("VR depth buffer culling set to {}", desired);
	}
}

//=============================================================================
// OPENVR VERSION DETECTION AND COMPATIBILITY
//=============================================================================

void VR::DetectOpenVRInfo()
{
	openVRInfo = {};

	auto result = VRDetection::Detect();

	openVRInfo.isAvailable = result.isAvailable;
	openVRInfo.isCompatible = result.isCompatible;
	openVRInfo.dllPath = result.dllPath;
	openVRInfo.version = result.version;
	openVRInfo.fileSize = result.fileSize;
	openVRInfo.modificationTime = result.modificationTime;
	openVRInfo.hasOverlayInterface = result.hasOverlayInterface;
	openVRInfo.hasSystemInterface = result.hasSystemInterface;
	openVRInfo.hasCompositorInterface = result.hasCompositorInterface;
	openVRInfo.runtimeType = result.runtimeType;
	openVRInfo.probingSucceeded = result.probingSucceeded;
}

bool VR::IsOpenVRCompatible() const
{
	return globals::game::isVR && openVRInfo.isCompatible;
}

void VR::Reset()
{
	stereoOpt.Reset();
}

float VR::GetHMDRefreshRate() const
{
	if (!globals::game::isVR)
		return 0.0f;
	auto* openvr = RE::BSOpenVR::GetSingleton();
	if (!openvr || !openvr->vrSystem)
		return 0.0f;
	vr::ETrackedPropertyError err = vr::TrackedProp_Success;
	float hz = openvr->vrSystem->GetFloatTrackedDeviceProperty(
		vr::k_unTrackedDeviceIndex_Hmd,
		vr::Prop_DisplayFrequency_Float,
		&err);
	return (err == vr::TrackedProp_Success && hz > 1.0f) ? hz : 0.0f;
}
