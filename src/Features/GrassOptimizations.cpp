#include "GrassOptimizations.h"

#include "GpuPass.h"
#include "GrassCollision.h"
#include "Hooks.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/Game.h"
#include "Utils/VersionedRelocation.h"
#include "Wind/Wind.h"

#define I18N_KEY_PREFIX "feature.grass_optimizations."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	GrassOptimizations::Settings,
	Enabled,
	FullDetailPixelSize,
	MinDensity,
	MeshCostBias,
	CostBiasStartDistance,
	InvisibleFadeCull,
	RenderDistanceOverride,
	EnableEdgeFade,
	EdgeFadeFraction,
	EnableOcclusionCulling,
	OcclusionDepthBias,
	OcclusionTightness,
	SimpleShadingPixelSize,
	EnableMeshLOD,
	EnableMidLOD,
	MidLODPixelSize,
	EnableFarLOD,
	FarLODPixelSize,
	MeshLODBandPixels)

namespace
{
	using GrassTechnique = SIE::ShaderCache::GrassShaderTechniques;

	bool IsGrassDepthTechnique()
	{
		const auto technique = SIE::ShaderCache::GetGrassTechnique(globals::state->currentPixelDescriptor);
		return technique == GrassTechnique::RenderDepth || technique == GrassTechnique::RenderDepthStencil;
	}
}

void GrassOptimizations::LoadSettings(json& o_json)
{
	settings = o_json;
}

void GrassOptimizations::SaveSettings(json& o_json)
{
	o_json = settings;
}

void GrassOptimizations::RestoreDefaultSettings()
{
	settings = {};
}

void GrassOptimizations::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Use GPU-driven grass culling and instanced draws. When disabled, grass renders through the vanilla path and all other settings are ignored."));
	}
	auto enabledGuard = Util::DisableGuard(!settings.Enabled);

	ImGui::SeparatorText(T(TKEY("distance"), "Distance & Fade"));

	ImGui::SliderFloat(T(TKEY("render_distance_override"), "Grass Render Distance"), &settings.RenderDistanceOverride, 0.0f, 100000.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("render_distance_override_tooltip"),
							  "Max grass render distance in units. 0 = use the game's INI cap (fGrassStartFadeDistance + fGrassFadeRange). A value above that cap extends the distance. Grass beyond the selected distance is removed."));
	}

	ImGui::Checkbox(T(TKEY("edge_fade"), "Soften Grass Edge"), &settings.EnableEdgeFade);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("edge_fade_tooltip"),
							  "Applies a vanilla-style grass fade near the Grass Optimizations render limit. Adjust its width in Advanced."));
	}

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("density"), "Density"));

	Util::PercentageSlider(T(TKEY("min_density"), "Minimum Density"), &settings.MinDensity);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("min_density_tooltip"),
							  "The lowest density targeted by thinning."));
	}

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("performance"), "Performance"));

	Util::PercentageSlider(T(TKEY("mesh_cost_bias"), "Mesh Cost Bias"), &settings.MeshCostBias);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("mesh_cost_bias_tooltip"),
							  "Higher values thin grass meshes with more triangles earlier and shorten their draw distance. At 0%, mesh cost has no effect."));
	}

	ImGui::Checkbox(T(TKEY("occlusion_culling"), "Occlusion Culling"), &settings.EnableOcclusionCulling);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("occlusion_culling_tooltip"),
							  "Skips grass hidden behind rocks, buildings and NPCs. Depending on how much grass is not visible, this may cost more than its benefits. If you see grass flickering when moving, try disabling this. Terrain such as hills is not treated as an occluder when Terrain Blending is enabled, which reduces the benefit."));
	}

	ImGui::Checkbox(T(TKEY("enable_mesh_lod"), "Enable Mesh LOD"), &settings.EnableMeshLOD);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_mesh_lod_tooltip"),
							  "Improves performance by swapping distant grass instances for a simpler LOD mesh, in two bands. Requires an LOD .nif per grass type at meshes\\LOD\\Grass\\<source-mesh-name>_LOD0.nif, plus an optional _LOD1.nif for the far band. Grass with no LOD mesh keeps its full mesh."));
	}

	ImGui::Spacing();
	if (ImGui::CollapsingHeader(T("menu.features.advanced", "Advanced"))) {
		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("mesh_cost"), "Mesh Cost"));

		ImGui::SliderFloat(T(TKEY("cost_bias_start_distance"), "Cost Bias Start Distance"), &settings.CostBiasStartDistance, 0.0f, 20000.0f, "%.0f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> tooltipLines = {
				T(TKEY("cost_bias_start_distance_tooltip"),
					"The bias starts at this distance and reaches full strength at twice this distance. Set to 0 to apply it everywhere."),
				Util::Units::FormatDistance(settings.CostBiasStartDistance)
			};
			Util::DrawMultiLineTooltip(tooltipLines);
		}

		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("culling"), "Culling"));

		ImGui::BeginDisabled(!settings.EnableEdgeFade);
		Util::PercentageSlider(T(TKEY("edge_fade_width"), "Edge Fade Width"), &settings.EdgeFadeFraction, 0.0f, 100.0f, "%.1f %%", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("edge_fade_width_tooltip"),
								  "Percentage of the effective grass render distance covered by the edge fade. At 25%, the fade starts three quarters of the way to the render limit. At 0%, the edge fade is disabled."));
		}
		ImGui::EndDisabled();

		ImGui::SliderFloat(T(TKEY("invisible_fade_cull"), "Invisible Fade Cull"), &settings.InvisibleFadeCull, 0.0f, 0.5f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("invisible_fade_cull_tooltip"),
								  "Skip drawing grass whose transparency is below this threshold. Grass with a fade value of zero is completely invisible and thus is removed early for performance reasons."));
		}

		Util::PercentageSlider(T(TKEY("occlusion_bias"), "Occlusion Bias"), &settings.OcclusionDepthBias, 0.0f, 20.0f);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("occlusion_bias_tooltip"),
								  "How far behind an occluder grass must sit before Occlusion Culling removes it, as a percentage of the occluder's distance from the camera, so it behaves the same near and far. Raise this if grass disappears around the edges of rocks and hills, lower it to reclaim more performance. Has no effect unless Occlusion Culling is enabled."));
		}

		ImGui::SliderFloat(T(TKEY("occlusion_tightness"), "Occlusion Tightness"), &settings.OcclusionTightness, 0.25f, 1.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("occlusion_tightness_tooltip"),
								  "How small each grass instance is treated as when testing whether it is hidden. At 1.0 grass is culled only once its nearest point is hidden. Lower values shrink both its footprint and that test depth, culling more grass behind occluders for extra performance at the cost of more popping along the edges of rocks and hills. Only affects per-instance culling, never whole patches, and has no effect unless Occlusion Culling is enabled."));
		}

		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("mesh_lod"), "Detail & LOD"));

		ImGui::SliderFloat(T(TKEY("full_detail_pixel_size"), "Thin Grass Below"), &settings.FullDetailPixelSize, 4.0f, 128.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("full_detail_pixel_size_tooltip"),
								  "Grass that is visually smaller than this on screen is gradually thinned out, down to Minimum Density. Raise it to thin grass closer to you and improve performance. Lower it to keep distant grass thicker."));
		}

		ImGui::SliderFloat(T(TKEY("simple_shading_px"), "Simple Shading Below"), &settings.SimpleShadingPixelSize, 0.0f, 32.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("simple_shading_px_tooltip"),
								  "Grass instances smaller than this size on screen will skip barely visible detail including contact shadows, specular highlights, and other complex grass visual elements. Zero disables this feature."));
		}

		ImGui::BeginDisabled(!settings.EnableMeshLOD);

		ImGui::Checkbox(T(TKEY("enable_mid_lod"), "Enable Middle LOD"), &settings.EnableMidLOD);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_mid_lod_tooltip"),
								  "Swaps mid-distance grass to the _LOD0.nif mesh. With this off, grass stays on its full mesh until the far band takes over."));
		}

		ImGui::SliderFloat(T(TKEY("mid_lod_pixel_size"), "Middle LOD Pixel Size"), &settings.MidLODPixelSize, 1.0f, 64.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("mid_lod_pixel_size_tooltip"),
								  "Instances whose on-screen radius is below this but above the Far LOD Pixel Size swap to the _LOD0.nif mesh."));
		}

		ImGui::Checkbox(T(TKEY("enable_far_lod"), "Enable Far LOD"), &settings.EnableFarLOD);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_far_lod_tooltip"),
								  "Swaps the most distant grass to the _LOD1.nif mesh. Grass types without that file reuse their _LOD0.nif, so the far band still gets its own brightness."));
		}

		ImGui::SliderFloat(T(TKEY("far_lod_pixel_size"), "Far LOD Pixel Size"), &settings.FarLODPixelSize, 1.0f, 64.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("far_lod_pixel_size_tooltip"),
								  "Instances whose on-screen radius is below this swap to the _LOD1.nif mesh. Values above the Middle LOD Pixel Size are clamped to it, since the far band is always the more distant of the two."));
		}

		ImGui::SliderFloat(T(TKEY("mesh_lod_band"), "Mesh LOD Transition Band"), &settings.MeshLODBandPixels, 0.0f, 16.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("mesh_lod_band_tooltip"),
								  "The range of on-screen sizes over which a random amount of meshes are swapped out before completely transitioning to the next LOD. Applies to both transitions. A wider range results in a smoother transition. Grass without a middle LOD mesh always uses a wide range for its far transition."));
		}

		ImGui::EndDisabled();
	}
}

bool GrassOptimizations::HasShaderDefine(RE::BSShader::Type shaderType)
{
	return active && shaderType == RE::BSShader::Type::Grass;
}

void GrassOptimizations::PostPostLoad()
{
	if (!::Hooks::IsGrassMeshLoadHookInstalled()) {
		loaded = false;
		failedLoadedMessage = T(TKEY("mesh_load_hook_failed"), "Grass mesh registration failed. Skyrim will render grass using its native renderer.");
		logger::error("[Grass Optimizations] {}", failedLoadedMessage);
		return;
	}
	Hooks::Install();
	active = true;
	if (!settings.Enabled)
		ApplyActive(false);
}

void GrassOptimizations::Reset()
{
	EndDrawPass();
	if (std::exchange(releaseGrassAtPresent, false))
		ownsGrass.store(false, std::memory_order_release);
	bucketStore.EndFrame();
	bucketStore.meshLibrary.CommitLoadedLODMeshes();
}

void GrassOptimizations::ClearShaderCache()
{
	cullCS.Reset();
	bucketStore.meshLibrary.ClearShaderCache();
}

RE::NiDirectionalLight* GrassOptimizations::GetSunLight()
{
	auto* sceneNode = globals::game::smState->shadowSceneNode[0];
	auto* sun = sceneNode ? sceneNode->GetRuntimeData().sunLight : nullptr;
	return sun ? skyrim_cast<RE::NiDirectionalLight*>(sun->light.get()) : nullptr;
}

void GrassOptimizations::UpdateGrass(const RE::NiCamera* cam, const CullView& view)
{
	auto* ctx = globals::d3d::context;

	if (!OwnsGrass())
		return;

	if (!GetCullCS()) {
		releaseGrassAtPresent = !cullCS.Pending();
		DisableOptimizedDraws();
		return;
	}

	if (auto* grassManager = RE::BGSGrassManager::GetSingleton())
		Hooks::NiNode_OnVisible::grassRoot.store(grassManager->grassNode.get(), std::memory_order_relaxed);

	timeAccum += globals::game::smState->timerValues[1];
	prevTimeBase = timeBase;
	timeBase = globals::game::smState->timerValues[4] * 0.0016666667f * 6.2831802f;
	// The storm time steps with vanilla's float grass timer, so it is only as precise as that timer; the double wrap only keeps the shader argument small.
	globals::features::wind.AdvanceGrassStormTime(timeBase - prevTimeBase);

	const auto iniFloat = [](const char* name, float fallback) {
		auto* setting = RE::GetINISetting(name);
		return setting ? setting->GetFloat() : fallback;
	};

	static auto* fadeInSetting = RE::GetINISetting("fGrassFadeInTime:Grass");
	const float fadeInTime = fadeInSetting ? fadeInSetting->GetFloat() : 0.0f;
	fadeInTimeRcp = fadeInTime > 0.0f ? 1.0f / fadeInTime : 1e6f;

	if (vanillaMaxDistance == 0.0f) {
		grassStartFadeDistance = iniFloat("fGrassStartFadeDistance:Grass", 6000.0f);
		vanillaMaxDistance = grassStartFadeDistance + iniFloat("fGrassFadeRange:Grass", 2000.0f);
	}

	maxGrassDistance = settings.RenderDistanceOverride > 0.0f ? settings.RenderDistanceOverride : vanillaMaxDistance;
	maxDistSq = maxGrassDistance * maxGrassDistance;

	// Start fading one frame early to avoid gaps when grass is replaced.
	bucketStore.BeginFrame({ settings.EnableMeshLOD, settings.EnableMidLOD, settings.EnableFarLOD, timeAccum - globals::game::smState->timerValues[1] });

	{
		CS_GPU_PASS("GrassOptimizations::UploadPending");
		bucketStore.UploadPending(ctx);
	}

	if (!cam) {
		DisableOptimizedDraws();
		return;
	}

	CullGrass(cam, view);
}

GrassOptimizations::GrassPassSetup GrassOptimizations::SetupGrassPass(RE::BSShader* shader, RE::BSRenderPass* pass)
{
	const auto* snapshot = ActiveSnapshot();
	if (const auto* group = snapshot ? snapshot->FindGroup(pass->geometry) : nullptr) {
		// Set up the first drawable bucket here. DrawInstanceTriShape handles the rest.
		const auto first = std::ranges::find_if(group->buckets, [this](const GrassBucket* bucket) { return IsBucketDrawable(*bucket); });
		if (first == group->buckets.end())
			return GrassPassSetup::kCovered;

		CaptureEngineBindings();
		SetupOptimizedPass(**first, IsGrassDepthTechnique());

		return GrassPassSetup::kOptimized;
	}

	// Native draws use the base shader.
	RestoreBasePassPS();

	// Restore material setup for draws that bypass optimized buckets.
	const auto* shaderProperty = pass->shaderProperty;
	if (loaded && shaderProperty && shaderProperty->material)
		Hooks::BSGrassShader_SetupMaterial::func(shader, static_cast<const RE::BSLightingShaderMaterialBase*>(shaderProperty->material));

	return GrassPassSetup::kNative;
}

void GrassOptimizations::SetupOptimizedPass(const GrassBucket& b, bool isDepthPass)
{
	ID3D11Buffer* bucketCB = cullBucketCB->CB();
	UINT windowFirst = (b.cullSlot * kSlotBytes + kSlotMaterialOffset) / 16;
	UINT geometryNum = globals::game::isVR ? 48 : 32;

	ctx1->VSSetConstantBuffers1(2, 1, &bucketCB, &windowFirst, &geometryNum);
	ctx1->PSSetConstantBuffers1(2, 1, &bucketCB, &windowFirst, &geometryNum);

	// Canopy heights use bucket constants, while shader flags stay shared.
	globals::state->SetGrassFlags(b.drawResources.key.draw.sphereNormal, b.drawResources.key.draw.pbrMaterial);

	if (b.drawResources.key.draw.pbrMaterial && !isDepthPass) {
		UINT materialNum = 16;
		ctx1->PSSetConstantBuffers1(1, 1, &bucketCB, &windowFirst, &materialNum);
	}
}

void GrassOptimizations::CaptureEngineBindings()
{
	if (engineBindings.valid || !ctx1)
		return;
	ctx1->VSGetConstantBuffers1(2, 1, engineBindings.buffers, engineBindings.first, engineBindings.count);
	ctx1->PSGetConstantBuffers1(1, 2, engineBindings.buffers + 1, engineBindings.first + 1, engineBindings.count + 1);
	engineBindings.valid = true;
}

void GrassOptimizations::TakeEngineBindings(ID3D11Buffer* (&a_saved)[5], UINT (&a_first)[5], UINT (&a_count)[5])
{
	if (!engineBindings.valid)
		return;
	static constexpr size_t kSavedSlots[3] = { 0, 3, 4 };
	for (size_t i = 0; i < 3; ++i) {
		const size_t slot = kSavedSlots[i];
		Util::SafeRelease(a_saved[slot]);
		a_saved[slot] = engineBindings.buffers[i];
		a_first[slot] = engineBindings.first[i];
		a_count[slot] = engineBindings.count[i];
		engineBindings.buffers[i] = nullptr;
	}
	engineBindings.valid = false;
}

bool GrassOptimizations::BindSpecializedPS(const GrassBucket& b, bool isSimplePass)
{
	auto* state = globals::state;
	auto* shaderCache = globals::shaderCache;
	if (!shaderCache->IsEnabled() || !state->currentShader || !state->customPixelShader)
		return false;

	if (!basePassPS)
		basePassPS = Util::AsReal(state->customPixelShader->shader);

	const bool isTruePbr = SIE::ShaderCache::GetGrassTechnique(state->currentPixelDescriptor) == GrassTechnique::TruePbr;
	const uint32_t baseDesc = state->modifiedPixelDescriptor;
	uint32_t desiredDesc = baseDesc;

	if (isSimplePass)
		desiredDesc |= static_cast<uint32_t>(SIE::ShaderCache::GrassShaderFlags::SimpleShading);
	else if (isTruePbr)
		desiredDesc = TruePBR::GetGrassPBRPixelDescriptor(desiredDesc, b.drawResources.key.material.constants.flags);

	// Displacement needs the alpha test to keep its offset inside the cutout.
	const bool hasDisplacement = !isSimplePass && isTruePbr &&
	                             (desiredDesc & static_cast<uint32_t>(SIE::ShaderCache::GrassShaderFlags::PbrNoDisplacement)) == 0;
	auto* shadowState = globals::game::shadowState;
	GET_INSTANCE_MEMBER(depthStencilDepthMode, shadowState)
	if (depthStencilDepthMode == RE::BSGraphics::DepthStencilDepthMode::kTestEqual && !hasDisplacement)
		desiredDesc &= ~static_cast<uint32_t>(SIE::ShaderCache::GrassShaderFlags::AlphaTest);

	auto* specialized = desiredDesc != baseDesc ? shaderCache->GetPixelShader(*state->currentShader, desiredDesc) : nullptr;
	auto* pixelShader = specialized ? Util::AsReal(specialized->shader) : basePassPS;
	if (pixelShader && pixelShader != boundOverridePS) {
		globals::d3d::context->PSSetShader(pixelShader, nullptr, 0);
		boundOverridePS = pixelShader;
	}

	return isSimplePass && specialized;
}

void GrassOptimizations::DrawBucketDrawGroup(GrassBucket& b, uint32_t drawGroup, uint32_t tier, bool simplePS)
{
	const auto& records = bucketStore.cullOutput.tiers[tier];
	if (!((activeDrawGroupMask >> drawGroup) & 1u) || !records)
		return;

	auto* ctx = globals::d3d::context;
	const uint64_t descVal = b.drawResources.key.vertexDesc;
	auto* meshVB = b.drawResources.vertexBuffer.get();
	auto* indexB = b.drawResources.indexBuffer.get();
	const UINT vertexStride = Util::VertexStrideFromDesc(descVal);
	if (!meshVB || !indexB || !vertexStride)
		return;

	ID3D11Buffer* vertexBuffer = meshVB;
	ID3D11Buffer* indexBuffer = indexB;
	UINT stride = vertexStride;
	uint64_t activeVertexDesc = descVal;

	if (tier) {
		const auto* lod = b.lodMeshes[tier - 1];
		if (!lod)
			return;

		vertexBuffer = lod->vertexBuffer;
		indexBuffer = lod->indexBuffer;
		stride = lod->vertexStride;
		activeVertexDesc = lod->vertexDesc;
	}

	// Profile the technique as one pass, closed by RestoreTechnique.
	if (!drawPass)
		drawPass.emplace("GrassOptimizations::IndirectDraw", GpuPassSpan::Spanning);

	auto shadowState = globals::game::shadowState;
	GET_INSTANCE_MEMBER(topology, shadowState)
	GET_INSTANCE_MEMBER(vertexDesc, shadowState)
	GET_INSTANCE_MEMBER(stateUpdateFlags, shadowState)
	GET_INSTANCE_MEMBER(PSResourceModifiedBits, shadowState)
	GET_INSTANCE_MEMBER(PSSamplerModifiedBits, shadowState)
	GET_INSTANCE_MEMBER(PSTexture, shadowState)
	GET_INSTANCE_MEMBER(depthStencilDepthMode, shadowState)
	GET_INSTANCE_MEMBER(alphaTestEnabled, shadowState)
	GET_INSTANCE_MEMBER(alphaTestRef, shadowState)
	if (topology != REX::W32::D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
		topology = REX::W32::D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	}

	if (vertexDesc != activeVertexDesc) {
		vertexDesc = activeVertexDesc;
		stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC);
	}

	// Only depth-writing draws contribute to the bucket's minimum alpha-test reference.
	if (depthStencilDepthMode != RE::BSGraphics::DepthStencilDepthMode::kTestEqual) {
		const float drawAlphaTestRef = alphaTestEnabled ? std::max(0.0f, alphaTestRef) : 0.0f;
		b.alphaTestRef = b.alphaTestRefKnown ? std::min(b.alphaTestRef, drawAlphaTestRef) : drawAlphaTestRef;
		b.alphaTestRefKnown = true;
	}

	const auto& textures = b.tierTextures[tier];
	const bool pbr = b.drawResources.key.draw.pbrMaterial;
	globals::game::shadowState->SetPSTexture(0, textures.diffuse->rendererTexture);

	if (pbr && !IsGrassDepthTechnique()) {
		// The full shader stands in while the simple one compiles, so it needs the source grass's maps.
		TruePBR::SetGrassPBRTextures(textures.pbrMaterial ? textures.pbrMaterial : b.tierTextures[0].pbrMaterial, simplePS);
		if (!textures.pbrMaterial)
			globals::game::shadowState->SetPSTexture(6, globals::game::graphicsState->GetRuntimeData().defaultTextureBlack->rendererTexture);
	}

	// Bind material textures together instead of committing each slot separately.
	constexpr uint32_t kMaterialTextureBits = 0xFF;
	const uint32_t materialTextures = PSResourceModifiedBits & kMaterialTextureBits;
	PSResourceModifiedBits &= ~kMaterialTextureBits;

	if (leanCommitReady && alphaTestRef == committedAlphaTestRef)
		stateUpdateFlags.reset(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_TEST_REF);

	const bool leanCommit = leanCommitReady && stateUpdateFlags.underlying() == 0 && !PSResourceModifiedBits &&
	                        !PSSamplerModifiedBits && globals::state->permutationData == globals::state->permutationDataPrevious;
	if (!leanCommit) {
		RE::BSGraphics::SetDirtyStates(false);
		committedAlphaTestRef = alphaTestRef;
		leanCommitReady = true;
	}
	if (materialTextures) {
		const uint32_t firstTexture = std::countr_zero(materialTextures);
		const uint32_t textureCount = std::bit_width(materialTextures) - firstTexture;
		ctx->PSSetShaderResources(firstTexture, textureCount, reinterpret_cast<ID3D11ShaderResourceView* const*>(&PSTexture[firstTexture]));
	}

	// Share complexity and canopy constants across LOD tiers.
	ID3D11Buffer* bucketCB = cullBucketCB->CB();
	UINT bucketFirst = (b.cullSlot * kSlotBytes + (drawGroup >= kTierCount ? kSlotSimpleOffset : 0u)) / 16;
	UINT bucketNum = 16;
	ctx1->VSSetConstantBuffers1(kBucketConstantSlot, 1, &bucketCB, &bucketFirst, &bucketNum);

	// A zero-stride instance stream satisfies the input layout while the shader reads cull records.
	ID3D11Buffer* vbs[2] = { vertexBuffer, vertexBuffer };
	const UINT strides[2] = { stride, 0 };
	const UINT offsets[2] = { 0, 0 };
	ctx->IASetIndexBuffer(indexBuffer, DXGI_FORMAT_R16_UINT, 0);
	ctx->IASetVertexBuffers(0, 2, vbs, strides, offsets);

	ID3D11ShaderResourceView* recordSRV = records->srv.get();
	ctx->VSSetShaderResources(2, 1, &recordSRV);
	if (!IsGrassDepthTechnique()) {
		const auto& lighting = bucketStore.cullOutput.lightingTiers[tier];
		ID3D11ShaderResourceView* lightingSRV = lighting ? lighting->srv.get() : nullptr;
		ctx->VSSetShaderResources(6, 1, &lightingSRV);
	}
	if (!pbr)
		ctx->VSSetShaderResources(5, 1, &textures.complexSRV);

	const uint32_t eyeCount = Util::EyeCount();
	ID3D11Buffer* eyeBuffer = eyeIndexCB->CB();
	const UINT eyeConstants = kEyeSlotBytes / 16;
	for (uint32_t eye = 0; eye < eyeCount; ++eye) {
		const UINT firstEyeConstant = eye * eyeConstants;
		ctx1->VSSetConstantBuffers1(kEyeConstantSlot, 1, &eyeBuffer, &firstEyeConstant, &eyeConstants);
		ctx->DrawIndexedInstancedIndirect(bucketStore.arguments->resource.get(), ((b.cullSlot * eyeCount + eye) * kDrawGroupCount + drawGroup) * kArgsStride);
	}
}

void GrassOptimizations::DrawBucket(GrassBucket& b, bool isSimplePass)
{
	const uint32_t baseDrawGroup = isSimplePass ? kTierCount : 0u;
	bool simpleShading = isSimplePass;
	bool simplePS = BindSpecializedPS(b, simpleShading);

	for (uint32_t tier = 0; tier < kTierCount; ++tier) {
		// Simple shading samples no PBR maps except emissive.
		const bool tierSimpleShading = isSimplePass || (b.drawResources.key.draw.pbrMaterial && !b.tierTextures[tier].pbrMaterial);
		if (tierSimpleShading != simpleShading)
			simplePS = BindSpecializedPS(b, simpleShading = tierSimpleShading);

		DrawBucketDrawGroup(b, baseDrawGroup + tier, tier, simplePS);
	}
}

void GrassOptimizations::RestoreBasePassPS()
{
	if (boundOverridePS && basePassPS && boundOverridePS != basePassPS)
		globals::d3d::context->PSSetShader(basePassPS, nullptr, 0);
	boundOverridePS = nullptr;
	basePassPS = nullptr;
	leanCommitReady = false;
}

void GrassOptimizations::EndDrawPass()
{
	RestoreBasePassPS();
	drawPass.reset();
}

void GrassOptimizations::Hooks::BSGrassShader_RestoreTechnique::thunk(RE::BSShader* This, std::uint32_t technique)
{
	globals::features::grassOptimizations.EndDrawPass();
	func(This, technique);
}

void GrassOptimizations::OnGrassMeshDestroyed(RE::BSMultiStreamInstanceTriShape* shape)
{
	bucketStore.StageRemoval(shape);
}

GrassOptimizations::Hooks::CPUBufferScope::CPUBufferScope() :
	previous(std::exchange(active, globals::features::grassOptimizations.OwnsGrass()))
{}

RE::BSGraphics::VertexBuffer* GrassOptimizations::Hooks::CreateVertexBuffer::thunk(void* manager, std::uint32_t byteWidth, void* data, std::uint64_t vertexDesc)
{
	if (!CPUBufferScope::active || !globals::features::grassOptimizations.OwnsGrass() || !data)
		return func(manager, byteWidth, data, vertexDesc);

	// The engine accepts a null GPU buffer and frees both CPU allocations.
	auto* vertexBuffer = static_cast<RE::BSGraphics::VertexBuffer*>(RE::malloc(sizeof(RE::BSGraphics::VertexBuffer)));
	void* copy = vertexBuffer ? RE::malloc(byteWidth) : nullptr;
	if (!copy) {
		RE::free(vertexBuffer);
		return func(manager, byteWidth, data, vertexDesc);
	}

	std::memcpy(copy, data, byteWidth);
	vertexBuffer->buffer = nullptr;
	vertexBuffer->m_data = copy;
	vertexBuffer->byteWidth = byteWidth;

	return vertexBuffer;
}

std::uint32_t GrassOptimizations::Hooks::AddGroup::thunk(RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t count, std::uint16_t* instanceData, std::uint32_t instanceShorts, float boundPadding)
{
	const auto index = WithOwnedGroups([&] { return func(shape, count, instanceData, instanceShorts, boundPadding); });
	globals::features::grassOptimizations.bucketStore.CaptureEngineGroup(shape, index);
	return index;
}

void GrassOptimizations::Hooks::DoneAddingInstances::thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSTArray<std::uint32_t>& groupIndices)
{
	AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
	WithOwnedGroups([&] { func(shape, groupIndices); });
	AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
}

void GrassOptimizations::Hooks::RemoveGroup::thunk(RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t index)
{
	globals::features::grassOptimizations.bucketStore.RemoveEngineGroup(shape, index, func.get());
}

std::uint32_t GrassOptimizations::Hooks::AddGroupGIDBuffer::thunk(RE::BSMultiStreamInstanceTriShape* a1, RE::BSMultiStreamInstanceTriShape::GroupHeader* a2, std::uint16_t* a3)
{
	const auto index = WithOwnedGroups([&] { return func(a1, a2, a3); });
	globals::features::grassOptimizations.bucketStore.CaptureEngineGroup(a1, index);
	return index;
}

void GrassOptimizations::Hooks::AddQueuedGroupGIDBuffer::thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSMultiStreamInstanceTriShape::GroupHeader* header, std::uint16_t* instanceData, RE::BSTArray<std::uint32_t>& groupIndices)
{
	AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
	WithOwnedGroups([&] { func(shape, header, instanceData, groupIndices); });
	AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
}

void GrassOptimizations::Hooks::AddQueuedGroupGIDFile::thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSStream* stream, RE::BSTArray<std::uint32_t>& groupIndices)
{
	AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
	WithOwnedGroups([&] { func(shape, stream, groupIndices); });
	AttachQueuedGroups::pendingCapture.store(true, std::memory_order_release);
}

void GrassOptimizations::Hooks::AttachQueuedGroups::thunk()
{
	const bool pending = pendingCapture.exchange(false, std::memory_order_acq_rel);
	func();

	// Preserve captures queued while attachment was running.
	if (pending || pendingCapture.load(std::memory_order_acquire))
		globals::features::grassOptimizations.bucketStore.CaptureQueuedGroups();
}

void GrassOptimizations::Hooks::AddGroupGIDFile::thunk(RE::BSMultiStreamInstanceTriShape* a1, RE::BSStream* a2)
{
	// The file loader does not return a group index, so identify the first changed slot.
	static thread_local std::vector<void*> groupsBefore;
	const auto& groups = a1->GetMultiStreamTrishapeRuntimeData().instanceGroups;
	groupsBefore.assign(groups.begin(), groups.end());

	WithOwnedGroups([&] { func(a1, a2); });

	uint32_t index = 0;
	while (index < groups.size() && (!groups[index] || (index < groupsBefore.size() && groups[index] == groupsBefore[index])))
		++index;

	if (index < groups.size())
		globals::features::grassOptimizations.bucketStore.CaptureEngineGroup(a1, index);
}

void GrassOptimizations::OnGrassMeshLoaded(RE::BSMultiStreamInstanceTriShape* shape, const RE::GrassParam* param, const char* modelPath)
{
	if (shape && modelPath)
		bucketStore.RegisterModel(shape, modelPath, GrassBucketStore::ClassifyWind(param, shape));
}

void GrassOptimizations::Hooks::NiNode_OnVisible::thunk(RE::NiNode* This, RE::NiCullingProcess* process, std::int32_t alphaGroupIndex)
{
	auto& self = globals::features::grassOptimizations;
	if (This != grassRoot.load(std::memory_order_relaxed) || !self.OwnsGrass())
		return func(This, process, alphaGroupIndex);

	// Preserve the engine's zero-radius visibility gate.
	if (std::bit_cast<std::uint32_t>(This->worldBound.radius) == 0 && !This->GetFlags().any(RE::NiAVObject::Flag::kAlwaysDraw))
		return;

	// Prefer the main view, with a fallback when it stops visiting the grass root.
	const auto frame = globals::game::graphicsState->GetFrameCount();
	const bool mainView = process->camera && process->camera == RE::Main::WorldRootCamera();
	if (mainView)
		mainViewVisitFrame.store(frame, std::memory_order_relaxed);

	const bool queueOptimized = mainView || frame - mainViewVisitFrame.load(std::memory_order_relaxed) > 2;

	// Draw bucket proxies instead of traversing native grass shapes.
	const auto* snapshot = self.bucketStore.GetCullSnapshot();
	if (queueOptimized && snapshot) {
		for (const auto& group : snapshot->proxyGroups)
			process->AppendVirtual(*group.proxy, alphaGroupIndex);
	}
}

void GrassOptimizations::Hooks::BSGrassShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* a2, std::uint32_t flags)
{
	auto& self = globals::features::grassOptimizations;

	// Cull with main-camera PerFrame data so shadows cannot change occlusion or fades. When no PerFrame
	// has matched the main camera for a few frames, cull from its camera-table entry instead.
	const auto frame = globals::game::graphicsState->GetFrameCount();
	if (self.lastFrame != frame) {
		self.QueueEnabledSync();
		const auto* cam = RE::Main::WorldRootCamera();
		Util::WorldCameraData worldCamera{};
		const bool hasWorldCamera = cam && Util::GetWorldCameraData(worldCamera);

		// PerFrame receives the camera table's posAdjust, which can differ from the camera's world translation.
		const bool mainCamera = !cam || IsMainCameraPerFrame(hasWorldCamera ? worldCamera.eyes[0].posAdjust : cam->world.translate);
		if (mainCamera)
			self.mainCameraFrame = frame;

		if (mainCamera) {
			const auto& frameBuffer = globals::game::frameBufferCached;
			CullView view{};
			for (uint32_t eye = 0; eye < Util::EyeCount(); ++eye) {
				const auto& posAdjust = frameBuffer.GetCameraPosAdjust(eye);
				view.eyes[eye] = { { posAdjust.x, posAdjust.y, posAdjust.z }, frameBuffer.GetCameraViewProj(eye), frameBuffer.GetCameraViewProjUnjittered(eye) };
			}
			self.UpdateGrass(cam, view);
			self.lastFrame = frame;
		} else if (hasWorldCamera && frame - self.mainCameraFrame > 2) {
			self.UpdateGrass(cam, worldCamera);
			self.lastFrame = frame;
		}
	}

	if (self.SetupGrassPass(This, a2) == GrassPassSetup::kNative)
		func(This, a2, flags);

	auto* shadowState = globals::game::shadowState;
	shadowState->SetPSTextureAddressMode(0, RE::BSGraphics::TextureAddressMode::kClampSClampT);
	shadowState->SetPSTextureFilterMode(0, RE::BSGraphics::TextureFilterMode::kAnisotropic);
}

void GrassOptimizations::Hooks::BSGrassShader_SetupMaterial::thunk(RE::BSShader* This, const RE::BSLightingShaderMaterialBase* material)
{
	if (!globals::features::grassOptimizations.loaded || !globals::features::grassOptimizations.active)
		func(This, material);
}

void GrassOptimizations::Hooks::DrawVanilla(RE::BSMultiStreamInstanceTriShape* geometry)
{
	auto& self = globals::features::grassOptimizations;
	// Native draws invalidate the cached bucket state.
	self.leanCommitReady = false;

	auto* ctx = globals::d3d::context;
	auto& groups = geometry->GetMultiStreamTrishapeRuntimeData().instanceGroups;

	if (auto& cb = self.vanillaDrawCB) {
		ID3D11Buffer* marker = cb->CB();
		ctx->VSSetConstantBuffers(kBucketConstantSlot, 1, &marker);
	}

	for (auto* curInstanceGroup : groups) {
		if (!curInstanceGroup || !curInstanceGroup->isVisible || !curInstanceGroup->vertexBuffer)
			continue;

		auto* vertexBuffer = curInstanceGroup->vertexBuffer;
		if (!vertexBuffer->buffer) {
			if (!vertexBuffer->m_data)
				continue;

			// CPU-only captures need a native buffer after optimized drawing is disabled.
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = static_cast<UINT>(vertexBuffer->byteWidth);
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
			const D3D11_SUBRESOURCE_DATA data{ vertexBuffer->m_data, 0, 0 };
			winrt::com_ptr<ID3D11Buffer> buffer;
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, &data, buffer.put())))
				continue;

			Util::SetResourceName(buffer.get(), "GrassOptimizations::NativeInstances");
			vertexBuffer->buffer = reinterpret_cast<REX::W32::ID3D11Buffer*>(buffer.detach());
		}

		globals::game::renderer->DrawIndexedInstancedTriangles(geometry->GetGeometryRuntimeData().rendererData, 0, geometry->GetTrishapeRuntimeData().triangleCount, curInstanceGroup->instanceCount, geometry->GetGeometryRuntimeData().vertexDesc, curInstanceGroup->vertexBuffer);
	}
}

void GrassOptimizations::Hooks::DrawInstanceTriShape::thunk(RE::BSRenderPass*, RE::BSMultiStreamInstanceTriShape* geometry)
{
	auto& self = globals::features::grassOptimizations;
	auto* context = globals::d3d::context;
	auto* context1 = self.ctx1.get();
	ID3D11Buffer* savedBuffers[5]{};
	ID3D11ShaderResourceView* savedInstanceViews[5]{};
	UINT firstConstants[5]{};
	UINT constantCounts[5]{};
	context->VSGetShaderResources(2, ARRAYSIZE(savedInstanceViews), savedInstanceViews);
	if (context1) {
		context1->VSGetConstantBuffers1(2, 1, savedBuffers, firstConstants, constantCounts);
		context1->VSGetConstantBuffers1(kEyeConstantSlot, 2, savedBuffers + 1, firstConstants + 1, constantCounts + 1);
		context1->PSGetConstantBuffers1(1, 2, savedBuffers + 3, firstConstants + 3, constantCounts + 3);
	} else {
		context->VSGetConstantBuffers(2, 1, savedBuffers);
		context->VSGetConstantBuffers(kEyeConstantSlot, 2, savedBuffers + 1);
		context->PSGetConstantBuffers(1, 2, savedBuffers + 3);
	}
	self.TakeEngineBindings(savedBuffers, firstConstants, constantCounts);
	const SKSE::stl::scope_exit restoreBindings([&]() noexcept {
		context->VSSetShaderResources(2, ARRAYSIZE(savedInstanceViews), savedInstanceViews);
		if (context1) {
			context1->VSSetConstantBuffers1(2, 1, savedBuffers, firstConstants, constantCounts);
			context1->VSSetConstantBuffers1(kEyeConstantSlot, 2, savedBuffers + 1, firstConstants + 1, constantCounts + 1);
			context1->PSSetConstantBuffers1(1, 2, savedBuffers + 3, firstConstants + 3, constantCounts + 3);
		} else {
			context->VSSetConstantBuffers(2, 1, savedBuffers);
			context->VSSetConstantBuffers(kEyeConstantSlot, 2, savedBuffers + 1);
			context->PSSetConstantBuffers(1, 2, savedBuffers + 3);
		}
		Util::SafeReleaseArray(savedBuffers);
		Util::SafeReleaseArray(savedInstanceViews);
	});

	const auto* snapshot = self.ActiveSnapshot();

	const auto* group = snapshot ? snapshot->FindGroup(geometry) : nullptr;
	if (!group) {
		DrawVanilla(geometry);
		return;
	}

	CS_GPU_PASS("GrassOptimizations::Draw");
	if (IsGrassDepthTechnique()) {
		// Draw near tiers first for early-Z rejection.
		for (uint32_t tier = 0; tier < kTierCount; ++tier) {
			for (auto* bucket : group->buckets) {
				if (!self.IsBucketDrawable(*bucket) || (tier && !bucket->lodMeshes[tier - 1]))
					continue;

				self.SetupOptimizedPass(*bucket, true);
				self.DrawBucketDrawGroup(*bucket, tier, tier);
				self.DrawBucketDrawGroup(*bucket, tier + kTierCount, tier);
			}
		}
		return;
	}

	for (const bool isSimplePass : { false, true }) {
		if (isSimplePass && !(self.activeDrawGroupMask >> kTierCount))
			break;

		for (auto* bucket : group->buckets) {
			if (!self.IsBucketDrawable(*bucket))
				continue;

			self.SetupOptimizedPass(*bucket, false);
			self.DrawBucket(*bucket, isSimplePass);
		}
	}
}

void GrassOptimizations::Hooks::Install()
{
	auto& trampoline = SKSE::GetTrampoline();

	REL::Relocation<std::uintptr_t> nodeVtable{ RE::VTABLE_NiNode[0] };
	NiNode_OnVisible::func = nodeVtable.write_vfunc(REL::Relocate(0x34, 0x34, 0x35), NiNode_OnVisible::thunk);
	REL::Relocation<std::uintptr_t> shapeVtable{ RE::VTABLE_BSMultiStreamInstanceTriShape[0] };
	DoneAddingInstances::func = shapeVtable.write_vfunc(REL::Relocate(0x3A, 0x3A, 0x3B), DoneAddingInstances::thunk);
	AddGroup::func = shapeVtable.write_vfunc(REL::Relocate(0x3C, 0x3C, 0x3D), AddGroup::thunk);
	RemoveGroup::func = shapeVtable.write_vfunc(REL::Relocate(0x3D, 0x3D, 0x3E), RemoveGroup::thunk);

	stl::write_vfunc<0x1E, CreateVertexBuffer>(RE::VTABLE_BSShaderResourceManager[0]);

	stl::write_vfunc<0x6, BSGrassShader_SetupGeometry>(RE::VTABLE_BSGrassShader[0]);
	stl::write_vfunc<0x4, BSGrassShader_SetupMaterial>(RE::VTABLE_BSGrassShader[0]);
	stl::write_vfunc<0x3, BSGrassShader_RestoreTechnique>(RE::VTABLE_BSGrassShader[0]);

	// Queued cache groups receive their indices during attachment.
	stl::write_thunk_call<AddQueuedGroupGIDBuffer>(REL::RelocationID(15205, 15373).address() + Util::VersionedRelocation::Select(0x7FF, 0x756, 0x768));
	stl::write_thunk_call<AddQueuedGroupGIDFile>(REL::RelocationID(15206, 15374).address() + REL::Relocate(0x394, 0x384));
	stl::detour_thunk<AttachQueuedGroups>(REL::VariantID(74603, 76335, 0xD8FFE0).address());

	stl::write_thunk_call<AddGroupGIDBuffer>(REL::RelocationID(15205, 15373).address() + Util::VersionedRelocation::Select(0x806, 0x75D, 0x76F));
	stl::write_thunk_call<AddGroupGIDFile>(REL::RelocationID(15206, 15374).address() + REL::Relocate(0x39B, 0x38B));

	// Spans the mov, call and branch patches below.
	drawLoopPatch.CaptureVanilla(REL::RelocationID(100847, 107637).address() + REL::Relocate(0x660, 0x648), 13);
	std::uint8_t patch[] = { 0x4C, 0x89, 0xF2 };  // mov rdx, r14
	REL::safe_write(REL::RelocationID(100847, 107637).address() + REL::Relocate(0x660, 0x648), patch, sizeof(patch));
	stl::write_thunk_call<DrawInstanceTriShape>(REL::RelocationID(100847, 107637).address() + REL::Relocate(0x663, 0x64B));
	// Branch target is the post-loop register-restore epilogue.
	trampoline.write_branch<5>(REL::RelocationID(100847, 107637).address() + REL::Relocate(0x668, 0x650), REL::RelocationID(100847, 107637).address() + REL::Relocate(0x759, 0x73A, 0x76F));

	drawLoopPatch.CaptureOptimized();

	// Skip mapping the vanilla dynamic fade buffer.
	if (REL::Module::IsAE()) {
		fadeBufferPatch.CaptureVanilla(REL::RelocationID(99996, 106685).address() + Util::VersionedRelocation::Select(0x595, 0x595, 0x6A2), 5);
		// 1.7.99 uploads PS PerGeometry at +0x66C..+0x69C; retain it before bypassing fade work.
		trampoline.write_branch<5>(
			REL::RelocationID(99996, 106685).address() + Util::VersionedRelocation::Select(0x595, 0x595, 0x6A2),
			REL::RelocationID(99996, 106685).address() + Util::VersionedRelocation::Select(0x6C6, 0x6C6, 0x7D6));
	} else {
		fadeBufferPatch.CaptureVanilla(REL::RelocationID(99996, 106685).address() + REL::Relocate(0x54D, 0x54D, 0x563), 5);
		// VR's compiled function has an extra per-frame buffer-cache check SE doesn't have.
		REL::safe_write(REL::RelocationID(99996, 106685).address() + REL::Relocate(0x54D, 0x54D, 0x563), REL::NOP5);
	}
	fadeBufferPatch.CaptureOptimized();

	logger::debug("[GRASS OPTIMIZATIONS] Installed hooks");
}

void GrassOptimizations::ApplyActive(bool a_active)
{
	if (a_active == active)
		return;
	if (!Hooks::SetEnginePatches(a_active)) {
		// Left mismatched, QueueEnabledSync would retry and log every frame.
		settings.Enabled = active;
		return;
	}
	active = a_active;
	// Turning the feature back on retries after a failed shader or buffer returned grass to the engine.
	if (a_active) {
		if (!cullCS && !cullCS.Pending())
			cullCS.Reset();
		ownsGrass.store(ctx1 && (GetCullCS() || cullCS.Pending()), std::memory_order_release);
	}
	DisableOptimizedDraws();
	lastFrame = UINT32_MAX;
	globals::shaderCache->Clear(RE::BSShader::Type::Grass);
}

void GrassOptimizations::QueueEnabledSync()
{
	if (!loaded || settings.Enabled == active || transitionQueued)
		return;
	if (auto* menu = globals::menu) {
		transitionQueued = true;
		menu->RequestRenderTask([this]() {
			transitionQueued = false;
			if (loaded)
				ApplyActive(settings.Enabled);
		});
	}
}

void GrassOptimizations::OnRuntimeDisabled()
{
	ApplyActive(false);
}

GrassOptimizations::Hooks::CodePatch GrassOptimizations::Hooks::drawLoopPatch;
GrassOptimizations::Hooks::CodePatch GrassOptimizations::Hooks::fadeBufferPatch;
