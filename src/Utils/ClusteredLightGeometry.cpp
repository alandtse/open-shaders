#include "ClusteredLightGeometry.h"
#include "LightingOwnership.h"

#include <mutex>

#include "Features/LightLimitFix/LightReadSafety.h"
#include "Features/LightLimitFix/ShadowCasterMath.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"

namespace
{
	using ClusteredLighting::GeometryCallbacks;
	GeometryCallbacks callbacks{};
	eastl::hash_map<RE::BSLight*, RE::NiLight*> effectLightValidationCache;

	bool OwnsProperty(const RE::BSShaderProperty* property)
	{
		return !callbacks.lightingOnly || (property && property->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get());
	}

	template <int Index>
	struct ValidLight
	{
		static bool thunk(RE::BSShaderProperty* property, RE::BSLight* light)
		{
			return func(property, light) && (!callbacks.enabled() || !OwnsProperty(property) || light->portalStrict || !light->portalGraph || light->IsShadowLight());
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t flags);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSEffectShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t flags);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSWaterShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t flags);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Every unguarded engine read on these types, VR layout: NiLight fade +0x15C,
	// diffuse +0x144, direction through +0x173; BSLight through its NiPointer slot.
	constexpr std::size_t kNiLightEngineReadSize = 0x174;
	constexpr std::size_t kBSLightEngineReadSize = 0x50;

	template <std::size_t Size>
	bool IsSafeLightRange(const void* a_ptr)
	{
		ZoneScopedN("LLF::EffectLightProbe");
		return ShadowCasterManager::IsPlausibleShadowLightPtr(reinterpret_cast<std::uintptr_t>(a_ptr)) &&
		       LightReadSafety::IsReadable<Size>(a_ptr);
	}

	// Render-thread state is revalidated for each pointer and frame.
	bool IsSafeDirectionalNiLight(const RE::NiLight* a_light)
	{
		static const RE::NiLight* validated = nullptr;
		static uint32_t validatedFrame = ~0u;
		const uint32_t frame = globals::state ? globals::state->frameCount : 0;
		if (a_light == validated && frame == validatedFrame)
			return true;
		if (!IsSafeLightRange<kNiLightEngineReadSize>(a_light))
			return false;
		validated = a_light;
		validatedFrame = frame;
		return true;
	}

	// Pointer plausibility cannot distinguish a live BSLight from stale mapped memory.
	// Keep the SEH read free of C++ unwinding objects for MSVC's __try restriction.
	RE::NiLight* SafeReadNiLight(RE::BSLight* a_light)
	{
#if defined(_MSC_VER)
		__try {
			return a_light->light.get();
		} __except (1) {
			return nullptr;
		}
#else
		return a_light->light.get();
#endif
	}
}

void BSLightingShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	// Engine derefs sceneLights[0]->light with no null check -> CTD on a null/
	// stale directional slot (#92). Skip the engine call when it isn't safe;
	// clamping numLights (sibling guard) can't help -- slot 0 is always read.
	bool directionalSlotSafe = true;
	if (Pass) {
		using ShadowCasterManager::IsPlausibleShadowLightPtr;
		RE::BSLight* dirLight = (Pass->numLights > 0 && Pass->sceneLights) ? Pass->sceneLights[0] : nullptr;
		// A stale-but-canonical dirLight passes the pointer-value check yet still AVs on
		// dirLight->light, so capture the NiLight under SEH and reuse it below (no second deref).
		RE::NiLight* niLight = IsPlausibleShadowLightPtr(reinterpret_cast<std::uintptr_t>(dirLight)) ? SafeReadNiLight(dirLight) : nullptr;
		if (Pass->numLights == 0 || !IsSafeDirectionalNiLight(niLight)) {
			directionalSlotSafe = false;
			// One stale light is hit by many passes per frame; dedupe on the NiLight value
			// so a single bad light logs once, not once per draw. Bounded total either way.
			// A separate first-log flag avoids suppressing an initial value that happens to
			// equal any chosen sentinel (garbage slots can be small integers like 0x1).
			static bool everLogged = false;
			static std::uintptr_t lastLoggedNiLight = 0;
			static int distinctLogged = 0;
			const auto niLightVal = reinterpret_cast<std::uintptr_t>(niLight);
			if ((!everLogged || niLightVal != lastLoggedNiLight) && distinctLogged++ < 20) {
				everLogged = true;
				lastLoggedNiLight = niLightVal;
				logger::warn(
					"[ClusteredLighting] BSLightingShader_SetupGeometry: directional sceneLights[0] unsafe "
					"(numLights={} BSLight=0x{:x} NiLight=0x{:x}); skipping engine SetupGeometry "
					"to avoid GeometrySetupConstantDirectionalLight null-deref (#92)",
					Pass->numLights,
					reinterpret_cast<std::uintptr_t>(dirLight),
					niLightVal);
			}
		}
	}

	// Run before/after even on skip so the strict-light CB is reset, not stale.
	if (callbacks.enabled())
		callbacks.before(Pass);
	if (directionalSlotSafe)
		func(This, Pass, RenderFlags);
	if (callbacks.enabled())
		callbacks.after(Pass);
}

void BSEffectShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	using EffectFlags = SIE::ShaderCache::EffectShaderFlags;
	constexpr auto sceneLightMask = static_cast<uint32_t>(EffectFlags::Lighting) | static_cast<uint32_t>(EffectFlags::Membrane);
	const auto* state = globals::state;
	const bool usesSceneLights = !state || state->currentShader != This ||
	                             (state->currentVertexDescriptor & sceneLightMask) == static_cast<uint32_t>(EffectFlags::Lighting);

	// Validate each raw scene-light pair on first use per frame; cache hits still SEH-read the
	// BSLight field so unmapped or changed entries fall back to the full guard.
	if (usesSceneLights && Pass && Pass->sceneLights && Pass->numLights > 0) {
		std::uint8_t validCount = 0;
		auto& validationCache = effectLightValidationCache;
		for (std::uint8_t i = 0; i < Pass->numLights; ++i) {
			RE::BSLight* bsLight = Pass->sceneLights[i];
			if (const auto cached = validationCache.find(bsLight); cached != validationCache.end()) {
				const auto currentNiLight = SafeReadNiLight(bsLight);
				if (currentNiLight == cached->second) {
					++validCount;
					continue;
				}
				validationCache.erase(cached);
			}

			if (!IsSafeLightRange<kBSLightEngineReadSize>(bsLight)) {
				static int loggedBsLight = 0;
				if (loggedBsLight++ < 10) {
					logger::warn(
						"[ClusteredLighting] BSEffectShader_SetupGeometry: bad BSLight* at "
						"sceneLights[{}]=0x{:x} numLights={}; clamping to {}",
						i, reinterpret_cast<std::uintptr_t>(bsLight), Pass->numLights, validCount);
				}
				break;
			}
			RE::NiLight* niLight = SafeReadNiLight(bsLight);
			if (!IsSafeLightRange<kNiLightEngineReadSize>(niLight)) {
				// Catches both NULL (engine cleared the NiPointer) and
				// garbage (BSLight memory recycled). NULL is the more common
				// observed failure -- the engine's loop has no null check
				// before reading [+0x134].
				static int loggedNiLight = 0;
				if (loggedNiLight++ < 10) {
					logger::warn(
						"[ClusteredLighting] BSEffectShader_SetupGeometry: bad NiLight at "
						"sceneLights[{}] (BSLight=0x{:x} NiLight=0x{:x}); clamping to {}",
						i,
						reinterpret_cast<std::uintptr_t>(bsLight),
						reinterpret_cast<std::uintptr_t>(niLight),
						validCount);
				}
				break;
			}

			validationCache.insert_or_assign(bsLight, niLight);
			++validCount;
		}
		if (validCount < Pass->numLights)
			Pass->numLights = validCount;
	}

	func(This, Pass, RenderFlags);
	if (!callbacks.lightingOnly && callbacks.enabled())
		callbacks.before(Pass);
	if (!callbacks.lightingOnly && callbacks.enabled())
		callbacks.after(Pass);
}

void BSWaterShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	// CloudShadows leaves cubemap depth in t17 without restoring it; rebind the 16-bit
	// scene depth the contact-shadow raymarch expects.
	if (callbacks.bindContactDepth) {
		auto* srv = Util::GetCurrentSceneDepthSRV(true);
		globals::d3d::context->PSSetShaderResources(17, 1, &srv);
	}
	if (!callbacks.lightingOnly && callbacks.enabled())
		callbacks.before(Pass);
	if (!callbacks.lightingOnly && callbacks.enabled())
		callbacks.after(Pass);
}

void ClusteredLighting::InstallGeometryHooks(const GeometryCallbacks& owner)
{
	if (!owner.enabled || !owner.before || !owner.populate || !owner.after) {
		logger::error("[ClusteredLighting] Incomplete geometry callback registration");
		return;
	}
	static std::once_flag installed;
	std::call_once(installed, [&] {
		callbacks = owner;
		stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
		stl::write_vfunc<0x6, BSEffectShader_SetupGeometry>(RE::VTABLE_BSEffectShader[0]);
		stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);
		stl::write_thunk_call<ValidLight<1>>(REL::RelocationID(100994, 107781).address() + 0x92);
		stl::write_thunk_call<ValidLight<2>>(REL::RelocationID(100997, 107784).address() + REL::Relocate(0x139, 0x12A, 0x133));
		stl::write_thunk_call<ValidLight<3>>(REL::RelocationID(101296, 108283).address() + REL::Relocate(0xB7, 0x7E));
	});
}

bool ClusteredLighting::PopulateGeometryLights(RE::BSRenderPass* pass)
{
	return LightingOwnership::PopulateIfOwned(callbacks.enabled && callbacks.enabled(), callbacks.lightingOnly, [&] { return pass && pass->geometry && OwnsProperty(pass->geometry->GetGeometryRuntimeData().shaderProperty.get()); }, [&] { callbacks.populate(pass); });
}

void ClusteredLighting::ResetGeometryValidation()
{
	effectLightValidationCache.clear();
}

RE::NiNode* ClusteredLighting::GetParentRoomNode(RE::NiAVObject* object)
{
	if (object == nullptr)
		return nullptr;

	static const auto* roomRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSMultiBoundRoom }.get();
	static const auto* portalRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSPortalSharedNode }.get();

	const auto* rtti = object->GetRTTI();
	if (rtti == roomRtti || rtti == portalRtti)
		return static_cast<RE::NiNode*>(object);

	return GetParentRoomNode(object->parent);
}

void ClusteredLighting::UnlockMagicLightLimit()
{
	if (auto* collection = globals::game::gameSettingCollection)
		if (auto* setting = collection->GetSetting("iMagicLightMaxCount"))
			setting->data.i = MAXINT32;
}

bool ClusteredLighting::IsWorldGeometry()
{
	const auto* smState = globals::game::smState;
	auto* accumulator = globals::game::currentAccumulator.get() ? *globals::game::currentAccumulator.get() : nullptr;
	return smState && accumulator && accumulator->GetRuntimeData().activeShadowSceneNode == smState->shadowSceneNode[0];
}
