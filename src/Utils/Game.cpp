#include "Game.h"

#include <atomic>
#include <cctype>
#include <cmath>
#include <limits>
#include <mutex>
#include <unordered_map>

#include "Features/SkySync.h"
#include "Form.h"
#include "Globals.h"
#include "State.h"
#include "StringUtils.h"

#define TDM_API_COMMONLIB
#include "TDM/TrueDirectionalMovementAPI.h"

namespace
{
	TDM_API::IVTDM2* targetLockAPI = nullptr;
	constexpr float kScreenProjectionEpsilon = 1e-5f;

	std::atomic_bool celestialTransitionHandlerAvailable{ false };
	std::atomic_bool timeJumpTransitionRequested{ false };
	std::atomic_bool gameLoadTransitionRequested{ false };
	std::atomic_uint32_t completedCelestialTransitionGeneration{ 0 };

	void ResetModelHandle(RE::ModelDBHandle& a_handle)
	{
		if (!a_handle)
			return;

		if (REL::Module::IsAE()) {
			auto* entry = a_handle.get();
			a_handle = {};
			static REL::Relocation<void (*)(RE::ModelDBHandle::U_Entry*)> release{ REL::ID(15443) };
			release(entry);
		} else {
			using Reset = RE::ModelDBHandle* (*)(RE::ModelDBHandle*, RE::ModelDBHandle::U_Entry*);
			static REL::Relocation<Reset> reset{ REL::ID(25746) };
			reset(&a_handle, nullptr);
		}
	}

	void MarkCelestialTransitionComplete()
	{
		completedCelestialTransitionGeneration.fetch_add(1, std::memory_order_release);
	}

	void RequestCelestialTransition(std::atomic_bool& a_request)
	{
		a_request.store(true, std::memory_order_release);
		if (!celestialTransitionHandlerAvailable.load(std::memory_order_acquire) &&
			a_request.exchange(false, std::memory_order_acq_rel)) {
			MarkCelestialTransitionComplete();
		}
	}
}

namespace Util
{
	void ForceWeather(RE::Sky* a_sky, RE::TESWeather* a_weather, bool a_override)
	{
		if (!a_sky)
			return;

		a_sky->ForceWeather(a_weather, a_override);
		if (a_sky->auroraRoot) {
			if (a_sky->root)
				a_sky->root->DetachChild(a_sky->auroraRoot.get());
			a_sky->auroraRoot.reset();
		}
		ResetModelHandle(a_sky->auroraModel);

		// Defer cloud-pass rebuilding until accumulation; render queues may still hold the current passes.
		if (a_sky->clouds) {
			for (const auto& cloud : a_sky->clouds->clouds) {
				if (cloud) {
					if (auto* property = skyrim_cast<RE::BSSkyShaderProperty*>(cloud->GetGeometryRuntimeData().shaderProperty.get()))
						property->lastRenderPassState = (std::numeric_limits<std::int32_t>::max)();
				}
			}
		}
	}

	void ReapplyWeatherLock(RE::Sky* a_sky, RE::TESWeather* a_weather)
	{
		if (!a_sky || !a_weather)
			return;

		// Resetting an already-settled sky restarts its region, sound and cloud state.
		if (a_sky->currentWeather == a_weather && !a_sky->lastWeather) {
			a_sky->overrideWeather = a_weather;
			a_sky->lastWeatherUpdate = a_sky->currentGameHour;
			return;
		}
		ForceWeather(a_sky, a_weather, true);
	}

	void SetCelestialTransitionHandlerAvailable(bool a_available)
	{
		celestialTransitionHandlerAvailable.store(a_available, std::memory_order_release);
		if (a_available)
			return;

		// Bitwise or, not ||: both requests must be drained even when the first one was already pending.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wbitwise-instead-of-logical"
		const bool hadPendingTransition = timeJumpTransitionRequested.exchange(false, std::memory_order_acq_rel) |
		                                  gameLoadTransitionRequested.exchange(false, std::memory_order_acq_rel);
#pragma clang diagnostic pop
		if (hadPendingTransition)
			MarkCelestialTransitionComplete();
	}

	void RequestTimeJumpTransition()
	{
		RequestCelestialTransition(timeJumpTransitionRequested);
	}

	void RequestGameLoadTransition()
	{
		RequestCelestialTransition(gameLoadTransitionRequested);
	}

	CelestialTransitionRequest ConsumeCelestialTransitionRequest()
	{
		if (!celestialTransitionHandlerAvailable.load(std::memory_order_acquire))
			return {};

		return {
			.timeJump = timeJumpTransitionRequested.exchange(false, std::memory_order_acq_rel),
			.gameLoad = gameLoadTransitionRequested.exchange(false, std::memory_order_acq_rel),
		};
	}

	void CompleteCelestialTransition()
	{
		MarkCelestialTransitionComplete();
	}

	std::uint32_t GetCompletedCelestialTransitionGeneration()
	{
		return completedCelestialTransitionGeneration.load(std::memory_order_acquire);
	}

	void StoreTransform3x4NoScale(DirectX::XMFLOAT3X4& Dest, const RE::NiTransform& Source)
	{
		//
		// Shove a Matrix3+Point3 directly into a float[3][4] with no modifications
		//
		// Dest[0][#] = Source.m_Rotate.m_pEntry[0][#];
		// Dest[0][3] = Source.m_Translate.x;
		// Dest[1][#] = Source.m_Rotate.m_pEntry[1][#];
		// Dest[1][3] = Source.m_Translate.x;
		// Dest[2][#] = Source.m_Rotate.m_pEntry[2][#];
		// Dest[2][3] = Source.m_Translate.x;
		//
		static_assert(sizeof(RE::NiTransform::rotate) == 3 * 3 * sizeof(float));  // NiMatrix3
		static_assert(sizeof(RE::NiTransform::translate) == 3 * sizeof(float));   // NiPoint3
		static_assert(offsetof(RE::NiTransform, translate) > offsetof(RE::NiTransform, rotate));

		_mm_store_ps(Dest.m[0], _mm_loadu_ps(Source.rotate.entry[0]));
		_mm_store_ps(Dest.m[1], _mm_loadu_ps(Source.rotate.entry[1]));
		_mm_store_ps(Dest.m[2], _mm_loadu_ps(Source.rotate.entry[2]));
		Dest.m[0][3] = Source.translate.x;
		Dest.m[1][3] = Source.translate.y;
		Dest.m[2][3] = Source.translate.z;
	}

	float4 TryGetWaterData(float offsetX, float offsetY, const RE::NiPoint3* a_eyePosition)
	{
		if (globals::game::shadowState) {
			if (auto tes = globals::game::tes) {
				auto position = a_eyePosition ? *a_eyePosition : GetEyePosition(0);
				position.x += offsetX;
				position.y += offsetY;
				if (auto cell = tes->GetCell(position)) {
					float4 data = float4(1.0f, 1.0f, 1.0f, -FLT_MAX);

					bool extraCellWater = false;

					if (auto extraCellWaterType = cell->extraList.GetByType<RE::ExtraCellWaterType>()) {
						if (auto water = extraCellWaterType->water) {
							{
								data = float4(float(water->data.deepWaterColor.red) + float(water->data.shallowWaterColor.red),
									float(water->data.deepWaterColor.green) + float(water->data.shallowWaterColor.green),
									float(water->data.deepWaterColor.blue) + float(water->data.shallowWaterColor.blue),
									0.0f);

								data.x /= 255.0f;
								data.y /= 255.0f;
								data.z /= 255.0f;

								data.x *= 0.5;
								data.y *= 0.5;
								data.z *= 0.5;
								extraCellWater = true;
							}
						}
					}

					if (!extraCellWater) {
						if (auto worldSpace = tes->GetRuntimeData2().worldSpace) {
							if (auto water = worldSpace->worldWater) {
								data = float4(float(water->data.deepWaterColor.red) + float(water->data.shallowWaterColor.red),
									float(water->data.deepWaterColor.green) + float(water->data.shallowWaterColor.green),
									float(water->data.deepWaterColor.blue) + float(water->data.shallowWaterColor.blue),
									0.0f);

								data.x /= 255.0f;
								data.y /= 255.0f;
								data.z /= 255.0f;

								data.x *= 0.5;
								data.y *= 0.5;
								data.z *= 0.5;
							}
						}
					}

					if (auto sky = globals::game::sky) {
						const auto& color = sky->skyColor[RE::TESWeather::ColorTypes::kWaterMultiplier];
						data.x *= color.red;
						data.y *= color.green;
						data.z *= color.blue;
					}

					data.w = cell->GetExteriorWaterHeight() - position.z;

					return data;
				}
			}
		}
		return float4(1.0f, 1.0f, 1.0f, -FLT_MAX);
	}

	void RequestTargetLockAPI()
	{
		targetLockAPI = reinterpret_cast<TDM_API::IVTDM2*>(TDM_API::RequestPluginAPI(TDM_API::InterfaceVersion::V2));
	}

	RE::ActorHandle GetTargetLockTarget()
	{
		return targetLockAPI ? targetLockAPI->GetCurrentTarget() : RE::ActorHandle{};
	}

	RE::ObjectRefHandle GetDialogueTarget()
	{
		const auto* topicManager = globals::game::menuTopicManager;
		if (!topicManager)
			return {};
		return topicManager->speaker ? topicManager->speaker : topicManager->lastSpeaker;
	}

	RE::NiPointer<RE::TESObjectREFR> GetSelectedConsoleReference()
	{
		return RE::Console::GetSelectedRef();
	}

	float GetCameraAspectRatio()
	{
		const auto* state = globals::state;
		if (!state || state->screenSize.x <= 0.0f || state->screenSize.y <= 0.0f)
			return kFallbackCameraAspect;
		return EyeWidth(state->screenSize.x) / state->screenSize.y;
	}

	float* GetWorldFOV()
	{
		const auto playerCamera = globals::game::playerCamera;
		return playerCamera && !globals::game::isVR ? &playerCamera->GetRuntimeData2().worldFOV : nullptr;
	}

	// Thanks Ershin!
	RE::NiPoint3 GetCameraPosition()
	{
		auto player = globals::game::player;
		auto playerCamera = globals::game::playerCamera;
		RE::NiPoint3 ret{};
		if (!playerCamera || !player)
			return ret;

		// VR changes both the camera-state layout and indices; mixing runtimes reads the wrong camera.
		const auto isVehicleOrBodyCamera = [&](const auto& runtimeData, RE::CameraState thirdPersonState, RE::CameraState mountState) {
			return playerCamera->currentState == runtimeData.cameraStates[RE::CameraStates::kFirstPerson] ||
			       playerCamera->currentState == runtimeData.cameraStates[thirdPersonState] ||
			       playerCamera->currentState == runtimeData.cameraStates[mountState];
		};
		if (globals::game::isVR ?
				isVehicleOrBodyCamera(*playerCamera->GetVRRuntimeData(), RE::CameraStates::kVRThirdPerson, RE::CameraStates::kVRMount) :
				isVehicleOrBodyCamera(playerCamera->GetRuntimeData(), RE::CameraStates::kThirdPerson, RE::CameraStates::kMount)) {
			RE::NiNode* root = playerCamera->cameraRoot.get();
			if (root) {
				ret.x = root->world.translate.x;
				ret.y = root->world.translate.y;
				ret.z = root->world.translate.z;
			}
		} else if (playerCamera->IsInFreeCameraMode()) {
			auto freeCameraState = static_cast<RE::FreeCameraState*>(playerCamera->currentState.get());
			ret = freeCameraState->translation;
		} else {
			RE::NiPoint3 playerPos = player->GetLookingAtLocation();

			ret.z = playerPos.z;
			ret.x = player->GetPositionX();
			ret.y = player->GetPositionY();
		}

		return ret;
	}

	RE::NiPoint3 GetReferenceFocusPosition(RE::TESObjectREFR* a_ref)
	{
		RE::NiPoint3 targetPosition = a_ref->GetPosition();
		if (a_ref->IsActor()) {
			auto head = a_ref->GetNodeByName("NPC Head [Head]");
			if (head)
				targetPosition = head->world.translate;
		}
		return targetPosition;
	}

	float GetCameraDistanceToReference(RE::TESObjectREFR* a_ref)
	{
		auto* camera = RE::Main::WorldRootCamera();
		RE::NiPoint3 cameraPosition = camera ? camera->world.translate : GetCameraPosition();
		return cameraPosition.GetDistance(GetReferenceFocusPosition(a_ref));
	}

	static bool ProjectWorldFocusCoord(decltype(RE::Main::WorldRootCamera()) camera, const RE::NiPoint3& position, float2& a_focusCoord)
	{
		float screenX = 0.0f;
		float screenY = 0.0f;
		float screenZ = 0.0f;
		if (!camera->WorldPtToScreenPt3(position, screenX, screenY, screenZ, kScreenProjectionEpsilon) ||
			!std::isfinite(screenX) || !std::isfinite(screenY) || screenZ <= 0.0f ||
			screenX < 0.0f || screenX > 1.0f || screenY < 0.0f || screenY > 1.0f) {
			return false;
		}

		// Engine projection uses bottom-left coordinates; depth sampling uses top-left.
		a_focusCoord = float2(screenX, 1.0f - screenY);
		return true;
	}

	bool GetReferenceFocusCoord(RE::TESObjectREFR* a_ref, float2& a_focusCoord)
	{
		auto* camera = RE::Main::WorldRootCamera();
		if (!a_ref || !camera || globals::game::isVR)
			return false;
		return ProjectWorldFocusCoord(camera, GetReferenceFocusPosition(a_ref), a_focusCoord);
	}

	bool GetWorldFocusCoord(const RE::NiPoint3& position, float2& a_focusCoord)
	{
		auto* camera = RE::Main::WorldRootCamera();
		if (!camera || globals::game::isVR)
			return false;
		return ProjectWorldFocusCoord(camera, position, a_focusCoord);
	}

	RE::NiPoint3 GetAverageEyePosition()
	{
		auto shadowState = globals::game::shadowState;
		if (!globals::game::isVR)
			return shadowState->GetRuntimeData().posAdjust.getEye();
		return (shadowState->GetVRRuntimeData().posAdjust.getEye(0) + shadowState->GetVRRuntimeData().posAdjust.getEye(1)) * 0.5f;
	}

	bool IsFirstPersonPass()
	{
		auto* accumulator = *globals::game::currentAccumulator.get();
		return accumulator && accumulator->GetRuntimeData().renderMode == RE::BSShaderAccumulator::RENDER_MODE::kFirstPersonView;
	}

	bool IsShadowMapPass()
	{
		using enum RE::BSShaderAccumulator::RENDER_MODE;
		const auto* current = globals::game::currentAccumulator.get();
		const auto* accumulator = current ? *current : nullptr;
		if (!accumulator)
			return false;
		const auto mode = accumulator->GetRuntimeData().renderMode;
		return mode == kShadowMapPlain || mode == kShadowMapClamped || mode == kShadowMapPb || mode == kShadowMapCube;
	}

	bool InGameImage(std::uintptr_t address)
	{
		static const auto image = [] {
			const auto base = REL::Module::get().base();
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
			return std::pair{ base, base + nt->OptionalHeader.SizeOfImage };
		}();
		return address >= image.first && address < image.second;
	}

	bool IsRenderPassFreed(const RE::BSRenderPass* pass, PassCheck check) noexcept
	{
		__try {
			const auto inImage = [](const void* object) { return object && Util::InGameImage(*static_cast<const std::uintptr_t*>(object)); };
			if (!pass || !inImage(pass->shader))
				return true;
			if (check == PassCheck::Shader)
				return false;
			return !inImage(pass->geometry) || !inImage(pass->shaderProperty) ||
			       pass->geometry->GetGeometryRuntimeData().shaderProperty.get() != pass->shaderProperty;
		} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
			return true;
		}
	}

	float GetPassDistance(const RE::BSGeometry& a_geometry)
	{
		if (IsFirstPersonPass())
			return 0.0f;
		return std::max(0.0f, a_geometry.worldBound.center.GetDistance(GetEyePosition(0)) - a_geometry.worldBound.radius);
	}

	RE::NiPoint3 GetEyePosition(int eyeIndex)
	{
		auto shadowState = globals::game::shadowState;
		if (!globals::game::isVR)
			return shadowState->GetRuntimeData().posAdjust.getEye();
		return shadowState->GetVRRuntimeData().posAdjust.getEye(eyeIndex);
	}

	RE::BSGraphics::ViewData GetCameraData(int eyeIndex)
	{
		auto shadowState = globals::game::shadowState;
		if (!globals::game::isVR) {
			return shadowState->GetRuntimeData().cameraData.getEye();
		}
		return shadowState->GetVRRuntimeData().cameraData.getEye(eyeIndex);
	}

	RE::BSGraphics::CameraStateData* FindWorldCameraEntry()
	{
		const auto* camera = RE::Main::WorldRootCamera();
		auto* state = globals::game::graphicsState;
		if (!camera || !state)
			return nullptr;
		auto* entry = state->FindCameraDataCache(camera, true);
		return entry ? entry : state->FindCameraDataCache(camera, false);
	}

	float4 GetCameraData()
	{
		const float cameraNear = *globals::game::cameraNear;
		const float cameraFar = *globals::game::cameraFar;

		float4 cameraData{};
		cameraData.x = cameraFar;
		cameraData.y = cameraNear;
		cameraData.z = cameraFar - cameraNear;
		cameraData.w = cameraFar * cameraNear;

		return cameraData;
	}

	bool GetTemporal()
	{
		auto* imageSpaceManager = globals::game::imageSpaceManager;
		if (!imageSpaceManager)
			return false;
		// VR keeps its own ISTemporalAA instance at a different offset.
		GET_INSTANCE_MEMBER_VRPTR(BSImagespaceShaderISTemporalAA, imageSpaceManager);
		return BSImagespaceShaderISTemporalAA && BSImagespaceShaderISTemporalAA->taaEnabled;
	}

	void SetTemporal(bool enabled)
	{
		auto* imageSpaceManager = globals::game::imageSpaceManager;
		if (!imageSpaceManager)
			return;
		GET_INSTANCE_MEMBER_VRPTR(BSImagespaceShaderISTemporalAA, imageSpaceManager);
		if (BSImagespaceShaderISTemporalAA)
			BSImagespaceShaderISTemporalAA->taaEnabled = enabled;
	}

	void DisableVanillaTAA()
	{
		if (auto* setting = RE::GetINISetting("bUseTAA:Display"))
			setting->data.b = false;
	}

	float GetVerticalFOVRad()
	{
		static float& cameraFOVDeg = (*(float*)(REL::RelocationID(513786, 388785).address()));  // FOV degrees
		float hFOVRad = DirectX::XMConvertToRadians(cameraFOVDeg);
		float unitHalfWidth = tan(hFOVRad / 2);                                                                // This is same as camera frustum RL
		float unitHalfHeight = unitHalfWidth / (globals::state->screenSize.x / globals::state->screenSize.y);  // frustum TB
		float vFOVRad = 2.0f * atan(unitHalfHeight);
		return vFOVRad;
	}

	float2 ConvertToDynamic(float2 a_size, bool a_ignoreLock)
	{
		auto viewport = globals::game::graphicsState;
		auto& runtimeData = viewport->GetRuntimeData();

		if (runtimeData.dynamicResolutionLock && !a_ignoreLock)
			return a_size;

		return float2(
			a_size.x * runtimeData.dynamicResolutionWidthRatio,
			a_size.y * runtimeData.dynamicResolutionHeightRatio);
	}

	DispatchCount GetScreenDispatchCount(bool a_dynamic)
	{
		float2 resolution = globals::state->screenSize;

		// Feature passes use the scaled render area even when the vanilla dynamic-resolution lock is set.
		if (a_dynamic)
			resolution = ConvertToDynamic(resolution, true);

		uint dispatchX = (uint)std::ceil(resolution.x / 8.0f);
		uint dispatchY = (uint)std::ceil(resolution.y / 8.0f);

		return { dispatchX, dispatchY };
	}

	ScreenRect ProjectBoxToScreenRect(const float3& a_center, const float3& a_halfExtent, float2 a_size, uint32_t a_eyeIndex)
	{
		const auto& frameBuffer = globals::game::frameBufferCached;
		const auto camera = frameBuffer.GetCameraPosAdjust(a_eyeIndex);
		const auto matrix = frameBuffer.GetCameraViewProjUnjittered(a_eyeIndex).Transpose();

		// Planes sit one pixel outside the view so jitter cannot move a rejected box on screen.
		const float marginX = 1.f + 2.f / a_size.x, marginY = 1.f + 2.f / a_size.y;
		uint32_t outside = 31u;
		bool crossesEye = false;
		float2 lower{ 1.f, 1.f }, upper{};
		for (uint32_t corner = 0; corner < 8; ++corner) {
			const float4 point{
				a_center.x + (corner & 1u ? a_halfExtent.x : -a_halfExtent.x) - camera.x,
				a_center.y + (corner & 2u ? a_halfExtent.y : -a_halfExtent.y) - camera.y,
				a_center.z + (corner & 4u ? a_halfExtent.z : -a_halfExtent.z) - camera.z, 1.f
			};
			const auto clip = float4::Transform(point, matrix);
			crossesEye |= clip.w <= 0.f;
			if (clip.w > 0.f) {
				const float x = clip.x / clip.w * .5f + .5f, y = .5f - clip.y / clip.w * .5f;
				lower = float2{ std::min(lower.x, x), std::min(lower.y, y) };
				upper = float2{ std::max(upper.x, x), std::max(upper.y, y) };
			}
			// Corner flags by plane; a plane that every corner is beyond rejects the box.
			outside &= (clip.x < -clip.w * marginX ? 1u : 0u) | (clip.x > clip.w * marginX ? 2u : 0u) |
			           (clip.y < -clip.w * marginY ? 4u : 0u) | (clip.y > clip.w * marginY ? 8u : 0u) | (clip.w <= 0.f ? 16u : 0u);
		}
		if (outside)
			return {};
		const float width = std::ceil(a_size.x), height = std::ceil(a_size.y);
		if (crossesEye)
			return { 0, 0, (uint)width, (uint)height };

		// A pixel of slack covers the projection jitter.
		return {
			(uint)std::max(0.f, std::floor(lower.x * a_size.x) - 1.f),
			(uint)std::max(0.f, std::floor(lower.y * a_size.y) - 1.f),
			(uint)std::min(width, std::ceil(upper.x * a_size.x) + 1.f),
			(uint)std::min(height, std::ceil(upper.y * a_size.y) + 1.f)
		};
	}

	bool IsDynamicResolution()
	{
		const static auto address = REL::RelocationID{ 508794, 380760 }.address();
		bool* bDynamicResolution = reinterpret_cast<bool*>(address);
		return *bDynamicResolution;
	}

	std::string FormatTESForm(const RE::TESForm* form)
	{
		if (!form) {
			return "nullptr";
		}

		// Get name and editor ID
		const char* rawName = form->GetName();
		const char* rawEditorID = form->GetFormEditorID();

		std::string name;
		std::string editorID = rawEditorID ? rawEditorID : "Unknown";

		// Check if name exists and is not just whitespace
		if (rawName && strlen(rawName) > 0) {
			std::string tempName(rawName);
			// Check if name is only whitespace
			bool isOnlyWhitespace = std::all_of(tempName.begin(), tempName.end(),
				[](unsigned char c) { return std::isspace(c); });

			if (!isOnlyWhitespace) {
				name = tempName;
			}
		}
		// Format the FormID part once
		std::string formIDStr = " - 0x" + std::format("{:08X}", form->GetFormID());

		// If no valid name, use editor ID as name and don't show it twice
		if (name.empty()) {
			return editorID + formIDStr;
		} else {
			return name + " " + editorID + formIDStr;
		}
	}
	std::string FormatWeather(const RE::TESWeather* weather)
	{
		if (!weather) {
			return "nullptr";
		}

		std::string baseFormat = FormatTESForm(weather);

		// Get all flag names for this weather using magic_enum
		std::vector<std::string> flagNames;
		uint32_t flags = weather->data.flags.underlying();

		if (flags == 0) {
			flagNames.push_back("None");
		} else {
			// Use magic_enum to iterate through all weather flags
			for (auto flagValue : magic_enum::enum_values<RE::TESWeather::WeatherDataFlag>()) {
				if (flagValue != RE::TESWeather::WeatherDataFlag::kNone &&
					weather->data.flags.any(flagValue)) {
					// Convert enum name to human-readable format
					std::string flagName = std::string(magic_enum::enum_name(flagValue));

					// Remove 'k' prefix and convert to readable format
					if (flagName.starts_with("k")) {
						flagName = flagName.substr(1);
					}

					// Convert specific cases to more readable names
					if (flagName == "PermAurora") {
						flagName = "Aurora";
					} else if (flagName == "AuroraFollowsSun") {
						flagName = "Aurora Sun";
					}

					flagNames.push_back(flagName);
				}
			}

			// Check for any unknown flags (flags not covered by the enum)
			uint32_t knownFlags = 0;
			for (auto flagValue : magic_enum::enum_values<RE::TESWeather::WeatherDataFlag>()) {
				if (flagValue != RE::TESWeather::WeatherDataFlag::kNone) {
					knownFlags |= static_cast<uint32_t>(flagValue);
				}
			}

			uint32_t unknownFlags = flags & ~knownFlags;
			if (unknownFlags != 0) {
				flagNames.push_back("Unknown(" + std::to_string(unknownFlags) + ")");
			}
		}

		// Join flag names with commas
		std::string flagsStr;
		for (size_t i = 0; i < flagNames.size(); ++i) {
			if (i > 0) {
				flagsStr += ", ";
			}
			flagsStr += flagNames[i];
		}

		return baseFormat + " [" + flagsStr + "]";
	}

	bool FrameChecker::IsNewFrame()
	{
		return IsNewFrame(globals::state->frameCount);
	}

	bool GraphSampleGate::ShouldSample()
	{
		return ShouldSample(globals::state->frameCount);
	}

	RE::BGSTextureSet* GetSeasonalSwap(RE::BGSTextureSet* textureSet)
	{
		if (textureSet == nullptr) {
			return nullptr;
		}

		if (textureSet->pad12C > 0) {
			if (auto* form = RE::TESForm::LookupByID<RE::BGSTextureSet>(textureSet->pad12C)) {
				return form;
			}
		}

		return textureSet;
	}

	RE::BGSTextureSet* ResolveSeasonalSwap(RE::BGSTextureSet* textureSet)
	{
		using GetAsShaderTextureSet = RE::BSTextureSet*(RE::BGSTextureSet*);
		// The call in TESObjectLAND::SetupMaterial that Seasons of Skyrim redirects to its swap lookup.
		static const auto lookUpSwap = []() -> GetAsShaderTextureSet* {
			constexpr std::uint8_t kCallOpcode = 0xE8;  // CALL rel32
			constexpr std::size_t kCallSize = 5;
			if (!IsSeasonsOfSkyrimLoaded())
				return nullptr;
			const auto site = REL::RelocationID(18368, 18791).address() + REL::Relocate(0x172, 0x174);
			if (*reinterpret_cast<const std::uint8_t*>(site) != kCallOpcode) {
				logger::warn("Seasons of Skyrim land texture hook not found; LOD land keeps its unswapped textures");
				return nullptr;
			}
			return reinterpret_cast<GetAsShaderTextureSet*>(site + kCallSize + *reinterpret_cast<const std::int32_t*>(site + 1));
		}();

		auto* swapped = textureSet && lookUpSwap ? lookUpSwap(textureSet) : nullptr;
		return swapped ? static_cast<RE::BGSTextureSet*>(swapped) : textureSet;
	}

	float GetSunVisibility(const RE::Sun* a_sun)
	{
		if (!a_sun || !a_sun->root || !a_sun->sunBaseNode || !a_sun->sunBase)
			return 0.0f;
		if (a_sun->root->GetFlags().any(RE::NiAVObject::Flag::kHidden) || a_sun->sunBaseNode->GetFlags().any(RE::NiAVObject::Flag::kHidden))
			return 0.0f;

		const auto property = skyrim_cast<RE::BSSkyShaderProperty*>(a_sun->sunBase->GetGeometryRuntimeData().shaderProperty.get());
		return property ? std::clamp(property->kBlendColor.alpha, 0.0f, 1.0f) : 0.0f;
	}

	float GetBillboardHalfTan(const RE::NiAVObject* a_billboard, const RE::NiPoint3& a_viewer, float a_fallback)
	{
		if (!a_billboard)
			return a_fallback;

		const auto& bound = a_billboard->worldBound;
		const float distance = bound.center.GetDistance(a_viewer);
		if (!std::isfinite(bound.radius) || !std::isfinite(distance) || bound.radius <= 0.0f || distance <= 0.0f)
			return a_fallback;

		// The bound sphere encloses the square billboard, so its half-width is radius / sqrt(2)
		return bound.radius * 0.70710678f / distance;
	}

	RE::TESObjectREFR* FindSceneOwner(const RE::NiAVObject* object, bool actorOnly, bool* readSucceeded) noexcept
	{
		constexpr uint32_t kParentLimit = 16;
		if (readSucceeded)
			*readSucceeded = true;
		__try {
			for (uint32_t depth = 0; object && depth < kParentLimit; ++depth, object = object->parent) {
				// Use the pinned CommonLib SE/AE and VR userData offsets without recursive lookup.
				if (auto* owner = REL::RelocateMember<RE::TESObjectREFR*>(object, 0x0F8, 0x110); owner && (!actorOnly || owner->IsActor()))
					return owner;
			}
		} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
			if (readSucceeded)
				*readSucceeded = false;
		}
		return nullptr;
	}

	const RE::TESObjectCELL* GetPlayerCell()
	{
		const auto* player = globals::game::player;
		return player ? player->GetParentCell() : nullptr;
	}

	std::optional<PlayerSpatialLocation> GetPlayerSpatialLocation()
	{
		const auto* cell = GetPlayerCell();
		if (!cell)
			return std::nullopt;
		const auto* player = globals::game::player;
		const auto* worldspace = cell->IsExteriorCell() ? player->GetWorldspace() : nullptr;
		return PlayerSpatialLocation{ cell, worldspace, player->GetPosition() };
	}

	bool IsInterior()
	{
		auto tes = RE::TES::GetSingleton();
		if (tes && !tes->interiorCell) {
			if (auto worldSpace = tes->GetRuntimeData2().worldSpace) {
				if (!worldSpace->flags.any(RE::TESWorldSpace::Flag::kNoSky, RE::TESWorldSpace::Flag::kFixedDimensions)) {
					return false;
				}
			}
		}
		return true;
	}

	std::string_view GetCurrentWorldspaceOrCellEditorID()
	{
		auto* tes = globals::game::tes;
		if (!tes)
			return {};
		const char* name = nullptr;
		if (tes->interiorCell)
			name = tes->interiorCell->GetFormEditorID();
		else if (auto* worldspace = tes->GetRuntimeData2().worldSpace)
			name = worldspace->GetFormEditorID();
		return name ? name : "";
	}

	bool IsObjectLODTree(const char* name, const RE::BSShaderProperty* property)
	{
		if (!name)
			return false;
		std::string_view geometryName(name);
		constexpr std::string_view treePassThrough = "treepassthru";
		if (geometryName.size() >= treePassThrough.size() && IEquals(geometryName.substr(0, treePassThrough.size()), treePassThrough))
			return true;
		if (!property || !property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided))
			return false;
		constexpr std::string_view largeRef = "-LargeRef";
		if (geometryName.size() > largeRef.size() && IEquals(geometryName.substr(geometryName.size() - largeRef.size()), largeRef))
			geometryName.remove_suffix(largeRef.size());
		for (const std::string_view category : { "obj"sv, "objHD"sv, "objpassthru"sv })
			if (IEquals(geometryName, category))
				return true;
		return false;
	}

	bool IsHarvestableFlora(RE::TESObjectREFR* a_ref)
	{
		if (!a_ref)
			return false;
		auto base = a_ref->GetObjectReference();
		if (!base)
			return false;
		switch (base->GetFormType()) {
		case RE::FormType::Flora:
			return true;
		case RE::FormType::Tree:
			return static_cast<RE::TESObjectTREE*>(base)->produceItem != nullptr;
		default:
			return false;
		}
	}

	RE::NiBound MergeBounds(const RE::NiBound& a_lhs, const RE::NiBound& a_rhs)
	{
		const RE::NiPoint3 delta = a_rhs.center - a_lhs.center;
		const float distance = delta.Length();
		if (distance + a_rhs.radius <= a_lhs.radius)
			return a_lhs;
		if (distance + a_lhs.radius <= a_rhs.radius)
			return a_rhs;
		RE::NiBound combined;
		combined.radius = 0.5f * (distance + a_lhs.radius + a_rhs.radius);
		combined.center = a_lhs.center + delta * ((combined.radius - a_lhs.radius) / distance);
		return combined;
	}

	float GetFractionalGameMonth(const RE::Calendar& calendar)
	{
		const auto month = std::min(calendar.GetMonth(), static_cast<uint32_t>(std::size(RE::Calendar::DAYS_IN_MONTH) - 1));
		return static_cast<float>(month) + (calendar.GetDay() - 1.0f + calendar.GetHour() / EnvironmentControls::kHoursPerDay) / RE::Calendar::DAYS_IN_MONTH[month];
	}

	std::optional<RE::BGSShaderParticleGeometryData::SETTING_VALUE> GetPrecipitationSetting(
		const RE::TESWeather* weather, RE::BGSShaderParticleGeometryData::DataID id)
	{
		auto* precipitation = weather ? weather->precipitationData : nullptr;
		if (!precipitation)
			return std::nullopt;
		const auto count = globals::game::isVR ? precipitation->GetVRRuntimeData().data.size() : precipitation->GetRuntimeData().data.size();
		if (count <= static_cast<unsigned>(id))
			return std::nullopt;
		return precipitation->GetSettingValue(id);
	}

	float GetPrecipitationIntensity(const RE::TESWeather* weather)
	{
		using DataID = RE::BGSShaderParticleGeometryData::DataID;
		const auto density = GetPrecipitationSetting(weather, DataID::kParticleDensity);
		const auto gravity = GetPrecipitationSetting(weather, DataID::kGravityVelocity);
		if (!density || !gravity)
			return 0.0f;
		const float intensity = density->f * gravity->f;
		return std::isfinite(intensity) ? intensity : 0.0f;
	}

	namespace
	{
		/** @brief Adds up the chance of all weathers in a list and of those that bring snow. */
		void CountSnow(RE::BSSimpleList<RE::WeatherType*>& a_list, float& o_snow, float& o_total)
		{
			for (const auto* entry : a_list) {
				if (!entry || !entry->weather)
					continue;
				const float chance = static_cast<float>(entry->chance);
				o_total += chance;
				if (entry->weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow))
					o_snow += chance;
			}
		}
	}

	std::optional<float> GetSnowyWeatherShare(RE::TESObjectCELL* a_cell)
	{
		float snow = 0.0f;
		float total = 0.0f;
		if (const auto regions = a_cell ? a_cell->GetRegionList(false) : nullptr) {
			for (const auto* region : *regions) {
				if (!region || !region->dataList)
					continue;
				for (auto* data : region->dataList->regionDataList)
					if (data && data->GetType() == RE::TESRegionData::Type::kWeather)
						CountSnow(static_cast<RE::TESRegionDataWeather*>(data)->weatherTypes, snow, total);
			}
		}
		// Places without their own weather list use the climate's
		const auto sky = globals::game::sky;
		if (total <= 0.0f && sky && sky->currentClimate)
			CountSnow(sky->currentClimate->weatherList, snow, total);
		return total > 0.0f ? std::optional(snow / total) : std::nullopt;
	}

	bool IsArchitecturalModel(const RE::TESModel* model)
	{
		if (!model || !model->GetModel())
			return false;
		const auto path = ToGameAssetPath(model->GetModel());
		return path.find("architecture\\") != std::string::npos || path.find("dungeons\\") != std::string::npos;
	}

	bool IsPlacedFireCandidate(RE::TESBoundObject* a_base)
	{
		if (!a_base)
			return false;
		switch (a_base->GetFormType()) {
		case RE::FormType::Static:
		case RE::FormType::MovableStatic:
		case RE::FormType::Light:
		case RE::FormType::Activator:
		case RE::FormType::TalkingActivator:
		case RE::FormType::Furniture:
			return true;
		default:
			return false;
		}
	}

	bool IsFireGeometry(RE::BSGeometry* a_geometry)
	{
		auto& data = a_geometry->GetGeometryRuntimeData();
		auto* property = data.shaderProperty.get();
		auto* alpha = data.alphaProperty.get();
		if (!property || !alpha || property->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get())
			return false;
		if (alpha->GetDestBlendMode() != RE::NiAlphaProperty::AlphaFunction::kOne)
			return false;
		auto* material = static_cast<RE::BSEffectShaderMaterial*>(property->material);
		if (!material)
			return false;

		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (property->flags.any(Flag::kSoftEffect))
			return !material->greyscaleTexturePath.empty() && property->flags.all(Flag::kGrayscaleToPaletteColor, Flag::kGrayscaleToPaletteAlpha);

		auto* particles = a_geometry->AsParticlesGeom();
		if (!particles || netimmerse_cast<RE::BSStripParticleSystem*>(a_geometry) || material->sourceTexturePath.empty())
			return false;
		auto* particleData = particles->GetParticlesRuntimeData().particleData.get();
		return particleData && particleData->GetParticlesRuntimeData().subTextureOffsetsCount != 0;
	}

	void CollectFireGeometry(RE::NiAVObject* a_object, bool a_hidden, bool& a_hasFire, std::vector<RE::NiBound>& a_samples)
	{
		if (!a_object)
			return;
		const bool hidden = a_hidden || a_object->GetAppCulled();
		if (auto* geometry = a_object->AsGeometry()) {
			if (!IsFireGeometry(geometry))
				return;
			a_hasFire = true;
			if (!hidden && geometry->worldBound.radius > 0.0f)
				a_samples.push_back(geometry->worldBound);
			return;
		}
		if (auto* node = a_object->AsNode()) {
			for (auto& child : node->GetChildren())
				CollectFireGeometry(child.get(), hidden, a_hasFire, a_samples);
		}
	}

	RE::TESWorldSpace* GetLandDataWorldspace(RE::TESWorldSpace* worldSpace)
	{
		while (worldSpace && worldSpace->parentWorld && worldSpace->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseLandData))
			worldSpace = worldSpace->parentWorld;
		return worldSpace;
	}

	void ForEachGridCell(const std::function<void(RE::TESObjectCELL& cell, int32_t x, int32_t y)>& visit)
	{
		const auto tes = globals::game::tes;
		if (!tes || !tes->gridCells)
			return;
		const auto& gridCells = tes->gridCells;
		const int32_t length = static_cast<int32_t>(gridCells->length);
		const int32_t offsetX = tes->currentGridX - (length >> 1);
		const int32_t offsetY = tes->currentGridY - (length >> 1);
		for (int32_t y = 0; y < length; ++y) {
			for (int32_t x = 0; x < length; ++x) {
				RE::TESObjectCELL* cell = nullptr;
				if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) {
					// Skyrim 1.7 added a shared lock around the terrain-cell map lookup, as in UnifiedWater.
					static REL::Relocation<RE::BSReadWriteLock*> terrainCellMapLock{ REL::ID(564236) };
					const RE::BSReadLockGuard lock(*terrainCellMapLock);
					cell = gridCells->GetCell(x, y);
				} else {
					cell = gridCells->GetCell(x, y);
				}
				if (cell)
					visit(*cell, x + offsetX, y + offsetY);
			}
		}
	}

	RE::TESWorldSpace* GetSkyWorldspace(RE::TESWorldSpace* worldSpace)
	{
		using enum RE::TESWorldSpace::ParentUseFlag;
		// The game takes a parent's climate for kUseClimateData alone; one that shares only the sky, as Markarth, names its own.
		while (worldSpace && worldSpace->parentWorld && (worldSpace->parentUseFlags.any(kUseClimateData) || (worldSpace->parentUseFlags.any(kUseSkyCell) && worldSpace->climate == worldSpace->parentWorld->climate)))
			worldSpace = worldSpace->parentWorld;
		return worldSpace;
	}

	void WorldToCell(const RE::NiPoint2& worldPos, int32_t& x, int32_t& y)
	{
		x = static_cast<int32_t>(floor(worldPos.x / ExteriorCellSize));
		y = static_cast<int32_t>(floor(worldPos.y / ExteriorCellSize));
	}

	void WorldToCell(const RE::NiPoint3& worldPos, int32_t& x, int32_t& y)
	{
		WorldToCell(RE::NiPoint2(worldPos.x, worldPos.y), x, y);
	}

	std::optional<ExteriorGrid> GetExteriorGrid()
	{
		const auto* tes = globals::game::tes;
		const auto* cells = tes ? tes->gridCells : nullptr;
		if (!cells || !cells->length || tes->interiorCell || !tes->GetRuntimeData2().worldSpace)
			return std::nullopt;
		const auto half = static_cast<int32_t>(cells->length / 2);
		return ExteriorGrid{ tes->currentGridX - half, tes->currentGridY - half, cells->length };
	}

	const RE::TESObjectLAND* GetLoadedLand(const ExteriorGrid& a_grid, uint32_t x, uint32_t y)
	{
		const RE::NiPoint3 center{ (a_grid.originX + static_cast<int32_t>(x) + 0.5f) * ExteriorCellSize, (a_grid.originY + static_cast<int32_t>(y) + 0.5f) * ExteriorCellSize, 0.0f };
		const auto* cell = globals::game::tes->GetCell(center);
		const auto* land = cell && cell->IsAttached() ? cell->GetRuntimeData().cellLand : nullptr;
		return land && land->loadedData ? land : nullptr;
	}

	std::uintptr_t MainUpdateCallSite()
	{
		const std::uintptr_t aeOffset = REL::Module::IsAtLeast(REL::Version(1, 7, 99, 0)) ? 0xC38 : 0xC26;
		return REL::RelocationID(35565, 36564).address() + REL::Relocate<std::uintptr_t>(0x748, aeOffset, 0x7EE);
	}

	void ComputeFrustumPlanes(RE::NiFrustumPlanes& out, const RE::NiFrustum& viewFrustum, const RE::NiTransform& transform, float edgePadding)
	{
		const __m128 forward = _mm_set_ps(0.0f, transform.rotate.entry[2][0], transform.rotate.entry[1][0], transform.rotate.entry[0][0]);
		const __m128 up = _mm_set_ps(0.0f, transform.rotate.entry[2][1], transform.rotate.entry[1][1], transform.rotate.entry[0][1]);
		const __m128 right = _mm_set_ps(0.0f, transform.rotate.entry[2][2], transform.rotate.entry[1][2], transform.rotate.entry[0][2]);
		const __m128 translation = _mm_set_ps(0.0f, transform.translate.z, transform.translate.y, transform.translate.x);

		const __m128 nearPoint = _mm_add_ps(translation, _mm_mul_ps(forward, _mm_set1_ps(viewFrustum.fNear)));
		const __m128 farPoint = _mm_add_ps(translation, _mm_mul_ps(forward, _mm_set1_ps(viewFrustum.fFar)));

		auto setPlane = [&](int planeIndex, __m128 normal, __m128 point) {
			alignas(16) float components[4];
			_mm_store_ps(components, normal);
			out.cullingPlanes[planeIndex].normal = { components[0], components[1], components[2] };
			out.cullingPlanes[planeIndex].constant = _mm_cvtss_f32(_mm_dp_ps(normal, point, 0x71));
		};

		setPlane(0, forward, nearPoint);
		const __m128 backward = _mm_xor_ps(forward, _mm_set1_ps(-0.0f));
		setPlane(1, backward, farPoint);

		if (viewFrustum.bOrtho) {
			setPlane(2, right, _mm_add_ps(translation, _mm_mul_ps(right, _mm_set1_ps(viewFrustum.fLeft))));
			setPlane(3, _mm_xor_ps(right, _mm_set1_ps(-0.0f)), _mm_add_ps(translation, _mm_mul_ps(right, _mm_set1_ps(viewFrustum.fRight))));
			setPlane(4, _mm_xor_ps(up, _mm_set1_ps(-0.0f)), _mm_add_ps(translation, _mm_mul_ps(up, _mm_set1_ps(viewFrustum.fTop))));
			setPlane(5, up, _mm_add_ps(translation, _mm_mul_ps(up, _mm_set1_ps(viewFrustum.fBottom))));
		} else {
			// Normalize each side plane from the camera axis and frustum slope.
			auto setSidePlane = [&](int planeIndex, __m128 axis, float slope, float forwardSign, float axisSign) {
				const float inverseLength = 1.0f / std::sqrt(slope * slope + 1.0f);
				const __m128 normal = _mm_add_ps(
					_mm_mul_ps(forward, _mm_set1_ps(forwardSign * slope * inverseLength)),
					_mm_mul_ps(axis, _mm_set1_ps(axisSign * inverseLength)));
				setPlane(planeIndex, normal, translation);
			};

			setSidePlane(2, right, viewFrustum.fLeft, -1.0f, +1.0f);
			setSidePlane(3, right, viewFrustum.fRight, +1.0f, -1.0f);
			setSidePlane(4, up, viewFrustum.fTop, +1.0f, -1.0f);
			setSidePlane(5, up, viewFrustum.fBottom, -1.0f, +1.0f);
		}

		out.activePlanes = RE::NiFrustumPlanes::ActivePlane(0x3F);

		for (int planeIndex = RE::NiFrustumPlanes::Planes::kLeft; planeIndex <= RE::NiFrustumPlanes::Planes::kBottom; planeIndex++)
			out.cullingPlanes[planeIndex].constant -= edgePadding;
	}

	void ComputeCameraRelativeFrustumPlanes(float (*out)[4], const Matrix& viewProj)
	{
		// Matches GrassCullingCS.hlsl's divide-by-zero guard convention (e.g. max(length(dvC), 1e-4)).
		constexpr float kPlaneNormalizeEpsilon = 1e-4f;

		const float rows[4][4] = {
			{ viewProj._11, viewProj._12, viewProj._13, viewProj._14 },
			{ viewProj._21, viewProj._22, viewProj._23, viewProj._24 },
			{ viewProj._31, viewProj._32, viewProj._33, viewProj._34 },
			{ viewProj._41, viewProj._42, viewProj._43, viewProj._44 }
		};

		const auto setPlane = [&](uint32_t index, uint32_t rowA, float signA, uint32_t rowB, float signB) {
			float plane[4];
			for (uint32_t component = 0; component < 4; ++component)
				plane[component] = rows[rowA][component] * signA + rows[rowB][component] * signB;
			const float invLength = 1.0f / std::max(std::sqrt(plane[0] * plane[0] + plane[1] * plane[1] + plane[2] * plane[2]), kPlaneNormalizeEpsilon);
			out[index][0] = plane[0] * invLength;
			out[index][1] = plane[1] * invLength;
			out[index][2] = plane[2] * invLength;
			out[index][3] = -plane[3] * invLength;
		};

		setPlane(0, 2, 1.0f, 2, 0.0f);
		setPlane(1, 3, 1.0f, 2, -1.0f);
		setPlane(2, 3, 1.0f, 0, 1.0f);
		setPlane(3, 3, 1.0f, 0, -1.0f);
		setPlane(4, 3, 1.0f, 1, -1.0f);
		setPlane(5, 3, 1.0f, 1, 1.0f);
	}

	bool IsSphereInFrustum(const RE::NiFrustumPlanes& frustum, const RE::NiPoint3& center, float radius)
	{
		return std::ranges::all_of(frustum.cullingPlanes, [&](const RE::NiPlane& plane) {
			return plane.normal.Dot(center) - plane.constant >= -radius;
		});
	}
}  // namespace Util

namespace Util::EnvironmentControls
{
	namespace
	{
		std::recursive_mutex environmentMutex;
		std::atomic<RE::TESWeather*> lockedWeather{ nullptr };
		std::atomic_bool weatherLockAvailable{ false };
		bool timePaused = false;
		float savedTimeScale = kDefaultTimeScale;
		bool timeRunningForMenu = false;
		bool restorePauseAfterMenu = false;
		// SKSE announces a save before the engine flags it, so the pause returns only this many frames after the last flagged one.
		constexpr uint32_t kFramesUntilPauseReturns = 30;
		uint32_t pauseReturnFrames = 0;
		constexpr float kHourLockTolerance = 0.001f;
		constexpr float kWeatherTransitionMidpoint = 0.5f;
		std::optional<RE::TESWeather*> scrubPreviousWeather;

		struct Preview
		{
			RE::TESWeather* weather = nullptr;
			std::optional<float> hour;
			RE::TESWeather* previousWeather = nullptr;
			bool previousTimePaused = false;
			float previousTimeScale = kDefaultTimeScale;
			float previousSavedTimeScale = kDefaultTimeScale;
		};
		std::optional<Preview> preview;

		RE::TESWeather* GetWeatherForTimeChange()
		{
			if (auto* weather = GetLockedWeather())
				return weather;
			auto* sky = globals::game::sky;
			return sky ? sky->currentWeather : nullptr;
		}

		void ApplyWeatherLock(RE::TESWeather* weather)
		{
			const auto* previous = lockedWeather.exchange(weather, std::memory_order_acq_rel);
			if (!weather && previous)
				if (auto* sky = globals::game::sky)
					sky->ReleaseWeatherOverride();
		}

		void PauseTimeInternal()
		{
			if (IsTimePaused())
				return;
			if (auto* calendar = globals::game::calendar; calendar && calendar->timeScale) {
				savedTimeScale = calendar->timeScale->value;
				calendar->timeScale->value = 0.0f;
				timePaused = true;
			}
		}

		void ResumeTimeInternal()
		{
			if (!timePaused)
				return;
			if (auto* calendar = globals::game::calendar; calendar && calendar->timeScale) {
				calendar->timeScale->value = savedTimeScale;
				timePaused = false;
			}
		}

		void RestorePreviewTime(const Preview& previous)
		{
			savedTimeScale = previous.previousSavedTimeScale;
			const bool pauseReturning = pauseReturnFrames > 0 && previous.previousTimePaused;
			if (!pauseReturning)
				pauseReturnFrames = 0;
			const bool needsRunningTime = timeRunningForMenu || pauseReturning;
			timePaused = previous.previousTimePaused && !needsRunningTime;
			if (timeRunningForMenu)
				restorePauseAfterMenu = previous.previousTimePaused;
			if (auto* calendar = globals::game::calendar; calendar && calendar->timeScale) {
				calendar->timeScale->value = needsRunningTime && previous.previousTimeScale <= 0.0f ?
				                                 (savedTimeScale > 0.0f ? savedTimeScale : kDefaultTimeScale) :
				                                 previous.previousTimeScale;
			}
		}
	}

	void SetWeatherLockAvailable()
	{
		weatherLockAvailable.store(true, std::memory_order_release);
	}

	bool IsWeatherLockAvailable()
	{
		return weatherLockAvailable.load(std::memory_order_acquire);
	}

	RE::TESWeather* GetLockedWeather()
	{
		return lockedWeather.load(std::memory_order_acquire);
	}

	void MaintainLocks()
	{
		std::scoped_lock lock(environmentMutex);
		if (auto* weather = GetLockedWeather()) {
			if (auto* sky = globals::game::sky) {
				const bool releasePending = sky->flags.any(RE::Sky::Flags::kReleaseWeatherOverride);
				if (releasePending || sky->currentWeather != weather || sky->overrideWeather != weather) {
					sky->flags.reset(RE::Sky::Flags::kReleaseWeatherOverride);
					Util::ReapplyWeatherLock(sky, weather);
				}
			}
		}
		if (!preview || !preview->hour || timeRunningForMenu)
			return;
		if (auto* calendar = globals::game::calendar; calendar && calendar->gameHour && calendar->timeScale) {
			if (pauseReturnFrames > 0) {
				if (std::abs(calendar->gameHour->value - *preview->hour) > kHourLockTolerance)
					RequestTimeJumpTransition();
				calendar->gameHour->value = *preview->hour;
				return;
			}
			calendar->timeScale->value = 0.0f;
			timePaused = true;
			if (std::abs(calendar->gameHour->value - *preview->hour) > kHourLockTolerance) {
				calendar->gameHour->value = *preview->hour;
				RequestTimeJumpTransition();
			}
		}
	}

	void SetLockedWeather(RE::TESWeather* weather)
	{
		std::scoped_lock lock(environmentMutex);
		EndGameHourScrub();
		StopPreview();
		ApplyWeatherLock(weather);
		MaintainLocks();
	}

	void ChangeWeather(RE::TESWeather* weather, bool instant)
	{
		std::scoped_lock lock(environmentMutex);
		auto* sky = globals::game::sky;
		if (!sky || !weather)
			return;
		EndGameHourScrub();
		const bool wasLocked = GetLockedWeather() != nullptr;
		StopPreview();
		if (wasLocked) {
			ApplyWeatherLock(weather);
			MaintainLocks();
		} else if (instant) {
			Util::ForceWeather(sky, weather, false);
		} else {
			sky->SetWeather(weather, true, false);
		}
	}

	void ResetWeather()
	{
		std::scoped_lock lock(environmentMutex);
		SetLockedWeather(nullptr);
		if (auto* sky = globals::game::sky)
			sky->ResetWeather();
	}

	void RefreshWeather(RE::TESWeather* weather)
	{
		std::scoped_lock lock(environmentMutex);
		if (auto* sky = globals::game::sky; sky && weather && sky->currentWeather == weather) {
			Util::ForceWeather(sky, weather, true);
			if (!GetLockedWeather())
				sky->ReleaseWeatherOverride();
			else
				MaintainLocks();
		}
	}

	void BeginGameHourScrub()
	{
		std::scoped_lock lock(environmentMutex);
		auto* calendar = globals::game::calendar;
		if (scrubPreviousWeather || timeRunningForMenu || !calendar || !calendar->gameHour)
			return;
		auto* weather = GetWeatherForTimeChange();
		if (auto* sky = globals::game::sky; sky && !GetLockedWeather() && sky->lastWeather &&
											(!weather || sky->currentWeatherPct <= kWeatherTransitionMidpoint))
			weather = sky->lastWeather;
		if (!weather || !globals::game::sky)
			return;
		scrubPreviousWeather = preview && preview->weather ? preview->previousWeather : GetLockedWeather();
		// Keep the preview weather through takeover, restoring its original lock when the slider releases.
		if (preview)
			preview->previousWeather = weather;
		StopPreview();
		ApplyWeatherLock(weather);
		MaintainLocks();
	}

	void EndGameHourScrub()
	{
		std::scoped_lock lock(environmentMutex);
		if (!scrubPreviousWeather)
			return;
		auto* previousWeather = *scrubPreviousWeather;
		scrubPreviousWeather.reset();
		ApplyWeatherLock(previousWeather);
		MaintainLocks();
	}

	bool SetGameHour(float hour, bool synchronize)
	{
		std::scoped_lock lock(environmentMutex);
		auto* calendar = globals::game::calendar;
		if (!calendar || !calendar->gameHour || !std::isfinite(hour) || hour < 0.0f || hour >= kHoursPerDay)
			return false;
		StopPreview();
		// Backward clock edits otherwise look like a midnight wrap and expire the weather override.
		if (auto* sky = globals::game::sky; sky && GetLockedWeather())
			sky->lastWeatherUpdate = hour;
		calendar->gameHour->value = hour;
		if (synchronize)
			RequestTimeJumpTransition();
		return true;
	}

	void SetTimeScale(float timeScale)
	{
		std::scoped_lock lock(environmentMutex);
		auto* calendar = globals::game::calendar;
		if (!calendar || !calendar->timeScale || !std::isfinite(timeScale) || timeScale < 0.0f)
			return;
		StopPreview();
		if (IsTimePaused() && pauseReturnFrames == 0)
			savedTimeScale = timeScale;
		else
			calendar->timeScale->value = timeScale;
	}

	bool IsTimePaused()
	{
		std::scoped_lock lock(environmentMutex);
		if (auto* calendar = globals::game::calendar; calendar && calendar->timeScale && calendar->timeScale->value > 0.0f)
			timePaused = false;
		return timePaused || pauseReturnFrames > 0;
	}

	bool IsTimePausedByPreview()
	{
		std::scoped_lock lock(environmentMutex);
		return preview && preview->hour && !preview->previousTimePaused;
	}

	float GetSavedTimeScale()
	{
		std::scoped_lock lock(environmentMutex);
		return savedTimeScale;
	}

	void PauseTime()
	{
		std::scoped_lock lock(environmentMutex);
		const auto returnFrames = pauseReturnFrames;
		StopPreview();
		pauseReturnFrames = returnFrames;
		if (timeRunningForMenu)
			restorePauseAfterMenu = true;
		else
			PauseTimeInternal();
	}

	void ResumeTime()
	{
		std::scoped_lock lock(environmentMutex);
		StopPreview();
		restorePauseAfterMenu = false;
		pauseReturnFrames = 0;
		ResumeTimeInternal();
	}

	void ReleaseTimeForSave()
	{
		std::scoped_lock lock(environmentMutex);
		if (!IsTimePaused() && !restorePauseAfterMenu)
			return;
		ResumeTimeInternal();
		if (!timePaused)
			pauseReturnFrames = kFramesUntilPauseReturns;
	}

	void ReturnPauseAfterSave()
	{
		std::scoped_lock lock(environmentMutex);
		if (pauseReturnFrames == 0)
			return;
		if (RE::BGSSaveLoadGame::GetSingleton()->GetSaveGameSaving())
			pauseReturnFrames = kFramesUntilPauseReturns;
		if (--pauseReturnFrames > 0)
			return;
		if (timeRunningForMenu)
			restorePauseAfterMenu = true;
		else
			PauseTimeInternal();
	}

	void ResetTimeScale()
	{
		std::scoped_lock lock(environmentMutex);
		SetTimeScale(kDefaultTimeScale);
	}

	void SetTimeRunningForMenu(bool needsRunningTime)
	{
		std::scoped_lock lock(environmentMutex);
		auto* calendar = globals::game::calendar;
		if (!calendar || !calendar->timeScale || timeRunningForMenu == needsRunningTime)
			return;
		timeRunningForMenu = needsRunningTime;
		if (needsRunningTime) {
			EndGameHourScrub();
			restorePauseAfterMenu = IsTimePaused();
			if (calendar->timeScale->value == 0.0f) {
				if (savedTimeScale <= 0.0f)
					savedTimeScale = kDefaultTimeScale;
				ResumeTimeInternal();
				if (calendar->timeScale->value == 0.0f)
					calendar->timeScale->value = savedTimeScale;
			}
		} else {
			if (restorePauseAfterMenu)
				PauseTimeInternal();
			restorePauseAfterMenu = false;
			MaintainLocks();
		}
	}

	bool StartPreview(RE::TESWeather* weather, std::optional<float> hour)
	{
		std::scoped_lock lock(environmentMutex);
		auto* calendar = globals::game::calendar;
		if (!weather && hour)
			weather = GetWeatherForTimeChange();
		if ((!weather && !hour) || timeRunningForMenu ||
			(weather && !globals::game::sky) ||
			(hour && (!std::isfinite(*hour) || *hour < 0.0f || *hour >= kHoursPerDay ||
						 !calendar || !calendar->gameHour || !calendar->timeScale)))
			return false;
		EndGameHourScrub();
		if (!preview)
			preview.emplace();
		if (weather && !preview->weather)
			preview->previousWeather = GetLockedWeather();
		if (hour && !preview->hour) {
			preview->previousTimePaused = IsTimePaused();
			const bool pauseReturning = pauseReturnFrames > 0;
			preview->previousTimeScale = pauseReturning ? 0.0f : calendar->timeScale->value;
			preview->previousSavedTimeScale = pauseReturning ? calendar->timeScale->value : savedTimeScale;
		} else if (!hour && preview->hour) {
			RestorePreviewTime(*preview);
		}
		preview->weather = weather;
		preview->hour = hour;
		if (weather)
			ApplyWeatherLock(weather);
		if (hour)
			PauseTimeInternal();
		MaintainLocks();
		return true;
	}

	void StopPreview()
	{
		std::scoped_lock lock(environmentMutex);
		if (!preview)
			return;
		const auto previous = *preview;
		preview.reset();
		if (previous.weather)
			ApplyWeatherLock(previous.previousWeather);
		if (previous.hour)
			RestorePreviewTime(previous);
		MaintainLocks();
	}

	bool IsPreviewActive()
	{
		std::scoped_lock lock(environmentMutex);
		return preview.has_value();
	}
}

float Util::GetSunVisibility()
{
	const auto sky = globals::game::sky;
	const auto sun = sky ? sky->sun : nullptr;
	if (!sun || !sun->root || !sun->sunBaseNode || !sun->sunBase)
		return 0.0f;
	if (sun->root->GetFlags().any(RE::NiAVObject::Flag::kHidden) || sun->sunBaseNode->GetFlags().any(RE::NiAVObject::Flag::kHidden))
		return 0.0f;

	const auto prop = skyrim_cast<RE::BSSkyShaderProperty*>(sun->sunBase->GetGeometryRuntimeData().shaderProperty.get());
	if (!prop)
		return 0.0f;

	const float alpha = prop->kBlendColor.alpha;
	return alpha > 0.0f ? std::min(alpha, 1.0f) : 0.0f;
}

RE::NiPoint3 Util::GetSunDirection()
{
	if (auto direction = globals::features::skySync.GetCelestialDirection(SkySync::Caster::Sun))
		return *direction;
	const auto sky = globals::game::sky;
	if (!sky || !sky->root || !sky->sun || !sky->sun->root)
		return { 0.0f, 0.0f, 1.0f };
	auto direction = sky->root->world.rotate * sky->sun->root->local.translate;
	if (direction.Unitize() <= FLT_EPSILON)
		return { 0.0f, 0.0f, 1.0f };
	return direction;
}

RE::NiPoint3 Util::GetMoonDirection(const RE::Moon* moon)
{
	const auto sky = globals::game::sky;
	if (!sky || !sky->root || !moon || !moon->root)
		return { 0.0f, 0.0f, 1.0f };
	if (moon == sky->masser || moon == sky->secunda) {
		const auto caster = moon == sky->masser ? SkySync::Caster::Masser : SkySync::Caster::Secunda;
		if (auto direction = globals::features::skySync.GetCelestialDirection(caster))
			return *direction;
	}
	auto direction = sky->root->world.rotate * Moon::GetFacingAxis(moon->root->local.rotate);
	if (direction.Unitize() <= FLT_EPSILON)
		return { 0.0f, 0.0f, 1.0f };
	return direction;
}

namespace Util::SceneTravel
{
	namespace
	{
		std::unordered_map<RE::FormID, std::string> locationCellCommands;
	}

	void CacheLocationDestinations()
	{
		locationCellCommands.clear();
		auto cells = Util::GetLoadedCells();
		std::ranges::sort(cells, [](const auto* left, const auto* right) {
			return std::pair{ left->IsInteriorCell(), left->GetFormID() } <
			       std::pair{ right->IsInteriorCell(), right->GetFormID() };
		});
		for (auto* cell : cells)
			if (const auto* location = cell->GetLocation())
				if (auto command = GetCommand(cell))
					locationCellCommands.try_emplace(location->GetFormID(), std::move(*command));
	}

	std::optional<std::string> GetCommand(RE::TESForm* destination, std::string_view cellEditorId)
	{
		const auto isIdentifier = [](std::string_view value) {
			return !value.empty() && std::ranges::all_of(value, [](unsigned char character) {
				return std::isalnum(character) != 0 || character == '_';
			});
		};
		auto* location = destination ? destination->As<RE::BGSLocation>() : nullptr;
		if (location) {
			const auto marker = location->worldLocMarker ? location->worldLocMarker.get() : nullptr;
			if (marker && marker->GetFormID() != 0 && marker->GetParentCell())
				return std::format("player.moveto {:08X}", marker->GetFormID());
		}
		if (isIdentifier(cellEditorId))
			return std::format("coc {}", cellEditorId);
		if (!destination)
			return std::nullopt;
		if (location) {
			const auto fallback = locationCellCommands.find(location->GetFormID());
			return fallback != locationCellCommands.end() ? std::optional{ fallback->second } : std::nullopt;
		}
		if (auto* cell = destination->As<RE::TESObjectCELL>()) {
			const auto editorId = Util::GetFormEditorID(cell);
			if (isIdentifier(editorId))
				return std::format("coc {}", editorId);
			if (cell->IsExteriorCell()) {
				const auto* coordinates = cell->GetCoordinates();
				const auto worldspaceId = Util::GetFormEditorID(cell->GetRuntimeData().worldSpace);
				if (coordinates && isIdentifier(worldspaceId))
					return std::format("cow {} {} {}", worldspaceId, coordinates->cellX, coordinates->cellY);
			}
		}
		if (auto* worldspace = destination->As<RE::TESWorldSpace>()) {
			const auto editorId = Util::GetFormEditorID(worldspace);
			if (isIdentifier(editorId))
				return std::format("cow {} {} {}", editorId, worldspace->fixedCenter.x, worldspace->fixedCenter.y);
		}
		return std::nullopt;
	}

	bool Go(RE::TESForm* destination, std::string_view cellEditorId)
	{
		if (!globals::game::player || !globals::game::player->parentCell || !globals::state ||
			globals::state->IsMainOrLoadingMenuOpen(globals::game::ui))
			return false;
		const auto command = GetCommand(destination, cellEditorId);
		if (!command)
			return false;
		SKSE::GetTaskInterface()->AddTask([command = *command] { RE::Console::ExecuteCommand(command.c_str()); });
		return true;
	}
}
