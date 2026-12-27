#include "SmokeVolume.h"

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/LightLimitFix.h"
#include "Features/PhysicalSky.h"
#include "Features/ScreenSpacePhysicalParticles/SmokeVolume/SmokeSelection.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/DevBenchArgs.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/LiveParticles.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/MainView.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/SceneFog.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/SceneShadowBindings.h"
#include "Features/Skylighting.h"
#include "Features/TerrainShadows.h"
#include "Features/VolumetricShadows.h"
#include "Globals.h"
#include "GpuPass.h"
#include "State.h"
#include "Utils/ActiveClusteredLighting.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"
#include "Utils/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <ranges>

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		constexpr auto kComputePath = L"Data\\Shaders\\ScreenSpacePhysicalParticles\\SmokeVolume\\SmokeVolumeCS.hlsl";
		constexpr auto kRenderPath = L"Data\\Shaders\\ScreenSpacePhysicalParticles\\SmokeVolume\\SmokeVolumeRender.hlsl";
		constexpr std::string_view kSmokeSystemPrefix = "smoke";
		// Root nodes of the open fires whose smoke shares one recipe: about 30 soft grey puffs rising 1.2 m.
		constexpr std::array<std::string_view, 3> kFireRootPrefixes{ "campfire01", "fireplacewood01burning", "fxfirewithembers" };
		// Cooking pots and spits stand lower than this over a fire; higher surfaces count as its roof.
		constexpr float kRoofClearance = 60.0F;
		// The tallest plume seen in game reached 300 units.
		constexpr float kRoofReach = 400.0F;
		constexpr std::uint32_t kMaximumActorHits = 3;
		// A ray that met an actor goes on this many units further.
		constexpr float kActorThickness = 60.0F;
		constexpr UINT kBoxVertices = 36;
		constexpr UINT kConstantSlot = 4;
		constexpr UINT kClusterSlot = 35;
		constexpr UINT kSkylightingSlot = 50;
		constexpr UINT kIBLSlot = 76;

		std::unique_ptr<Texture3D> CreateVolumeTexture(const std::array<std::uint32_t, 3>& a_size, DXGI_FORMAT a_format, const std::string& a_name)
		{
			D3D11_TEXTURE3D_DESC desc{};
			desc.Width = a_size[0];
			desc.Height = a_size[1];
			desc.Depth = a_size[2];
			desc.MipLevels = 1;
			desc.Format = a_format;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			auto texture = std::make_unique<Texture3D>(desc, a_name.c_str());
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = a_format;
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
			srv.Texture3D.MipLevels = 1;
			texture->CreateSRV(srv);
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = a_format;
			uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
			uav.Texture3D.WSize = a_size[2];
			texture->CreateUAV(uav);
			return texture;
		}

		/** @brief Share of the way from one point to another at which a ray meets something solid that is not an actor; 1 when it is clear. */
		float TraceSolid(const float3& a_from, const float3& a_to)
		{
			auto* tes = globals::game::tes;
			if (!tes)
				return 1.0F;
			const float scale = RE::bhkWorld::GetWorldScale();
			const float length = float3::Distance(a_from, a_to);
			float start = 0.0F;
			for (std::uint32_t attempt = 0; attempt < kMaximumActorHits && start < 1.0F; ++attempt) {
				const float3 from = float3::Lerp(a_from, a_to, start);
				RE::bhkPickData pick{};
				pick.rayInput.from = RE::hkVector4(from.x * scale, from.y * scale, from.z * scale, 0.0F);
				pick.rayInput.to = RE::hkVector4(a_to.x * scale, a_to.y * scale, a_to.z * scale, 0.0F);
				pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kLOS);
				tes->Pick(pick);
				if (!pick.rayOutput.HasHit())
					return 1.0F;
				const float hit = std::lerp(start, 1.0F, std::clamp(pick.rayOutput.hitFraction, 0.0F, 1.0F));
				const auto* collidable = pick.rayOutput.rootCollidable;
				const auto* reference = collidable ? RE::TESHavokUtilities::FindCollidableRef(*collidable) : nullptr;
				if (!reference || !reference->Is(RE::FormType::ActorCharacter))
					return hit;
				start = hit + kActorThickness / length;
			}
			return 1.0F;
		}

		/** @brief The surroundings of one fire: looks ceilings and walls up in the game's collision, through the fire's map. */
		struct Room
		{
			Smoke::RoofMap& map;
			float baseZ{};

			[[nodiscard]] float Find(float a_x, float a_y) const
			{
				const float3 from{ a_x, a_y, baseZ + kRoofClearance };
				const float hit = TraceSolid(from, { a_x, a_y, baseZ + kRoofReach });
				return hit < 1.0F ? std::lerp(from.z, baseZ + kRoofReach, hit) : Smoke::kNoRoof;
			}
			[[nodiscard]] float Ceiling(float a_x, float a_y)
			{
				return map.Ceiling(a_x, a_y, [this](float a_columnX, float a_columnY) { return Find(a_columnX, a_columnY); });
			}
			[[nodiscard]] bool HasWall(const float3& a_from, const float3& a_to)
			{
				return map.HasWall(
					a_from, a_to, [this](float a_x, float a_y) { return Find(a_x, a_y); }, [](const float3& a_start, const float3& a_end) { return TraceSolid(a_start, a_end) < 1.0F; });
			}
		};
	}

	SmokeVolumes::SmokeVolumes() = default;
	SmokeVolumes::~SmokeVolumes() = default;
	SmokeVolumes& SmokeVolumes::GetSingleton() noexcept
	{
		static SmokeVolumes instance;
		return instance;
	}

	const RE::NiNode* SmokeVolumes::FindFire(const RE::NiParticleSystem& a_system)
	{
		const char* name = a_system.name.c_str();
		if (!name || !Util::IStartsWith(name, kSmokeSystemPrefix))
			return nullptr;
		for (const RE::NiNode* node = a_system.parent; node; node = node->parent) {
			const char* nodeName = node->name.c_str();
			if (nodeName && std::ranges::any_of(kFireRootPrefixes, [nodeName](std::string_view prefix) { return Util::IStartsWith(nodeName, prefix); }))
				return node;
		}
		return nullptr;
	}

	bool SmokeVolumes::Observe(RE::NiParticleSystem& a_system)
	{
		const RE::NiNode* root = Enabled() ? FindFire(a_system) : nullptr;
		if (!root)
			return false;
		const auto* data = FindReadableParticles(a_system);
		if (!data)
			return false;

		static thread_local std::vector<Puff> puffs;
		puffs.clear();
		const auto* colors = data->GetParticlesRuntimeData().color;
		VisitLiveParticles(a_system, *data, [colors](const LiveParticle& particle) {
			const float opacity = colors ? colors[particle.index].alpha : 1.0F;
			if (std::isfinite(opacity) && opacity > 0.0F)
				puffs.push_back({ Util::ToFloat3(particle.center), particle.radius, std::min(opacity, 1.0F), particle.lifespan, particle.age });
			return puffs.size() < kMaximumPuffs;
		});

		std::scoped_lock lock(fireMutex);
		auto fire = std::ranges::find(fires, &a_system, &Fire::system);
		if (fire == fires.end()) {
			if (puffs.empty() || fires.size() >= kMaximumFires)
				return false;
			fire = fires.insert(fires.end(), Fire{ &a_system });
		}
		fire->base = Util::ToFloat3(root->world.translate);
		fire->puffs.assign(puffs.begin(), puffs.end());
		FitGrid(*fire);
		fire->missedFrames = 0;
		return true;
	}

	void SmokeVolumes::FitGrid(Fire& a_fire)
	{
		if (a_fire.puffs.empty())
			return;
		a_fire.minimum = a_fire.maximum = a_fire.puffs.front().center;
		for (const auto& puff : a_fire.puffs) {
			const float3 extent{ puff.radius, puff.radius, puff.radius };
			a_fire.minimum = float3::Min(a_fire.minimum, puff.center - extent);
			a_fire.maximum = float3::Max(a_fire.maximum, puff.center + extent);
		}
		const float3 size = a_fire.maximum - a_fire.minimum;
		const auto fit = [](float a_current, float a_extent, std::uint32_t a_gridVoxels) {
			return Smoke::FitVoxelSize(a_current, a_extent, a_gridVoxels, kMarginVoxels, kFinestVoxel, kCoarsestVoxel);
		};
		a_fire.voxelSize = {
			fit(a_fire.voxelSize.x, size.x, kGridSize[0]),
			fit(a_fire.voxelSize.y, size.y, kGridSize[1]),
			fit(a_fire.voxelSize.z, size.z, kGridSize[2])
		};
	}

	bool SmokeVolumes::HasWork()
	{
		if (!Enabled())
			return false;
		std::scoped_lock lock(fireMutex);
		return !fires.empty();
	}

	bool SmokeVolumes::Replaces(const RE::BSGeometry* a_geometry) noexcept
	{
		return Enabled() && globals::state->inWorld && hiddenSystems.Skip(a_geometry, globals::state->frameCount);
	}

	void SmokeVolumes::Reset()
	{
		std::scoped_lock lock(fireMutex);
		fires.clear();
	}

	bool SmokeVolumes::ShadersReady() const noexcept
	{
		return densityCS && lightingCS && vertexShader && pixelShader;
	}

	void SmokeVolumes::QueueShaders(Util::AsyncShaderSet& a_set)
	{
		Util::AsyncShaderSet::Defines lighting{ { "SMOKE_LIGHTING", "" } };
		ClusteredLighting::AppendShaderDefines(lighting);
		if (globals::features::effects11.loaded)
			lighting.emplace_back("EFFECTS11", "");
		if (globals::features::skylighting.loaded)
			lighting.emplace_back("SKYLIGHTING", "");
		if (globals::features::volumetricShadows.loaded)
			lighting.emplace_back("VOLUMETRIC_SHADOWS", "");
		AppendSceneLightDefines(lighting);
		a_set.Add<ID3D11ComputeShader>(densityCS, kComputePath, {}, "DensityMain");
		a_set.Add<ID3D11ComputeShader>(lightingCS, kComputePath, std::move(lighting), "LightingMain");
		a_set.Add<ID3D11VertexShader>(vertexShader, kRenderPath, { { "VSHADER", "" } }, "VSMain");
		a_set.Add<ID3D11PixelShader>(pixelShader, kRenderPath, { { "PSHADER", "" } }, "PSMain");
	}

	bool SmokeVolumes::EnsureShaders()
	{
		if (recompileRequested.exchange(false, std::memory_order_relaxed))
			shaders.Cancel();
		shaders.Update([this](Util::AsyncShaderSet& a_set) { QueueShaders(a_set); });
		return ShadersReady();
	}

	void SmokeVolumes::EnsureVolume(Volume& a_volume)
	{
		if (a_volume.constants)
			return;
		const auto index = std::distance(volumes.data(), &a_volume);
		const auto name = [index](const char* part) { return std::format("SSPP::SmokeVolume{}::{}", index, part); };
		a_volume.density = CreateVolumeTexture(kGridSize, DXGI_FORMAT_R16_FLOAT, name("Density"));
		a_volume.lighting = CreateVolumeTexture(kGridSize, DXGI_FORMAT_R16G16B16A16_FLOAT, name("Lighting"));
		a_volume.puffs = std::make_unique<StructuredBuffer>(StructuredBufferDesc<Puff>(kMaximumPuffs), kMaximumPuffs, name("Puffs").c_str());
		a_volume.puffs->CreateSRV();
		a_volume.constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Constants>(), name("Constants").c_str());
	}

	SmokeVolumes::Systems SmokeVolumes::SelectFires(const Systems& a_hidden, std::vector<Fire>& a_drawn)
	{
		static thread_local std::vector<Smoke::Candidate<RE::BSGeometry>> candidates;
		candidates.clear();
		MainView view;
		const bool haveView = MainView::Read(view, kFrustumPadding);
		const auto eye = view.Center();
		const auto distanceTo = [&eye](const Fire& fire) { return float3::Distance(0.5F * (fire.minimum + fire.maximum), eye); };
		const auto isVisible = [&](const Fire& fire) {
			// Smoke that slid along a roof reaches further than the game's particles.
			const auto roof = std::ranges::find(roofs, fire.system, &Roof::system);
			const bool roofed = tuning.roofSpread && roof != roofs.end();
			const float3 minimum = roofed ? float3::Min(fire.minimum, roof->minimum) : fire.minimum;
			const float3 maximum = roofed ? float3::Max(fire.maximum, roof->maximum) : fire.maximum;
			const float3 center = 0.5F * (minimum + maximum);
			return !haveView || std::ranges::any_of(view.frustums | std::views::take(Util::EyeCount()), [&](const RE::NiFrustumPlanes& frustum) {
				return Util::IsSphereInFrustum(frustum, { center.x, center.y, center.z }, float3::Distance(center, maximum));
			});
		};
		{
			std::scoped_lock lock(fireMutex);
			ReplacedSprites::AgeTracked(fires, IsTimeStopped());
			for (const auto& fire : fires) {
				if (fire.puffs.empty())
					continue;
				const bool hidden = std::ranges::contains(a_hidden, fire.system);
				const bool visible = isVisible(fire);
				if (hidden && visible)
					a_drawn.push_back(fire);
				candidates.push_back({ fire.system, distanceTo(fire), visible, hidden });
			}
		}
		std::ranges::sort(a_drawn, std::ranges::greater{}, distanceTo);
		return haveView ? Smoke::PickFires(candidates, kMaximumVolumes, kMaximumDistance) : a_hidden;
	}

	void SmokeVolumes::ApplyRoof(Fire& a_fire)
	{
		auto roof = std::ranges::find(roofs, a_fire.system, &Roof::system);
		if (roof == roofs.end())
			roof = roofs.insert(roofs.end(), Roof{ a_fire.system, a_fire.base, a_fire.voxelSize });
		else if (float3::Distance(roof->base, a_fire.base) > Smoke::RoofMap::kColumnWidth)
			*roof = Roof{ a_fire.system, a_fire.base, a_fire.voxelSize };
		roof->lastFrame = globals::state->frameCount;

		Room room{ roof->map, roof->base.z };
		// Fires take turns, so their rechecks fall on different frames.
		const auto turn = static_cast<std::uint32_t>(std::distance(roofs.begin(), roof));
		if ((roof->lastFrame + turn) % kRoofRefreshFrames == 0)
			roof->map.RefreshNext([&room](float a_x, float a_y) { return room.Find(a_x, a_y); });
		std::vector<Smoke::RoofTrack> tracks;
		tracks.reserve(a_fire.puffs.size());
		for (auto& puff : a_fire.puffs) {
			const auto previous = std::ranges::find(roof->tracks, puff.seed, &Smoke::RoofTrack::seed);
			const auto& track = tracks.emplace_back(Smoke::AdvanceRoof(previous == roof->tracks.end() ? nullptr : std::to_address(previous),
				{ puff.seed, puff.age, puff.center, puff.radius }, roof->base, room));
			// A wider puff holds the same smoke, so it is thinner.
			const float growth = track.Growth();
			puff.center = track.center;
			puff.radius *= growth;
			puff.opacity *= track.visibility / (growth * growth);
			puff.ceiling = track.ceiling;
			spreadPuffs += track.slid > 0.0F ? 1U : 0U;
		}
		roof->tracks = std::move(tracks);
		a_fire.voxelSize = roof->voxelSize;
		FitGrid(a_fire);
		roof->voxelSize = a_fire.voxelSize;
		roof->minimum = a_fire.minimum;
		roof->maximum = a_fire.maximum;
	}

	bool SmokeVolumes::Upload(Volume& a_volume, Fire& a_fire, bool a_lightFootprint, bool a_sceneGammaTarget)
	{
		const auto& minimum = a_fire.minimum;
		const auto& maximum = a_fire.maximum;
		const auto& voxel = a_fire.voxelSize;
		const float3 gridExtent{ kGridSize[0] * voxel.x, kGridSize[1] * voxel.y, kGridSize[2] * voxel.z };
		// The grid stands on the lowest puff and moves in whole voxels, so still smoke never crawls through the lattice.
		const auto snap = [](float a_value, float a_voxel) { return std::floor(a_value / a_voxel) * a_voxel; };
		const float3 origin{
			snap(0.5F * (minimum.x + maximum.x - gridExtent.x), voxel.x),
			snap(0.5F * (minimum.y + maximum.y - gridExtent.y), voxel.y),
			snap(minimum.z - kMarginVoxels * voxel.z, voxel.z)
		};
		Constants constants{};
		constants.volumeOrigin = origin;
		constants.voxelSize = voxel;
		constants.boxMin = float3::Max(minimum - origin, float3::Zero);
		constants.boxMax = float3::Min(maximum - origin, gridExtent);
		constants.puffCount = static_cast<std::uint32_t>(a_fire.puffs.size());
		constants.gridSize = kGridSize;
		constants.extinctionScale = tuning.extinctionScale;
		constants.stepLimit = tuning.stepLimit;
		constants.noiseFrequency = tuning.noiseFrequency;
		constants.erosion = tuning.erosion;
		constants.churn = tuning.churn;
		constants.jitter = tuning.jitter;
		constants.nearFadeDistance = tuning.nearFadeDistance;
		constants.albedo = tuning.albedo;
		constants.sunScatter = tuning.sunScatter;
		constants.pointLightScatter = tuning.pointLightScatter;
		constants.sceneGammaTarget = a_sceneGammaTarget ? 1U : 0U;
		constants.applyLightFootprint = a_lightFootprint ? 1U : 0U;
		const auto fog = SceneFog::Read();
		constants.fogParameters = fog.parameters;
		constants.fogNear = fog.nearColor;
		constants.fogFar = fog.farColor;
		if (constants.boxMin.x >= constants.boxMax.x || constants.boxMin.y >= constants.boxMax.y || constants.boxMin.z >= constants.boxMax.z)
			return false;
		for (auto& puff : a_fire.puffs) {
			puff.center -= origin;
			puff.ceiling -= origin.z;
		}
		a_volume.constants->Update(constants);
		a_volume.puffs->UpdatePartial(a_fire.puffs.data(), a_fire.puffs.size() * sizeof(Puff));
		a_volume.layerGroups = Smoke::LayerGroups(constants.boxMax.z, voxel.z, kMarginVoxels, kGridSize[2], kThreadGroupSize);
		return true;
	}

	void SmokeVolumes::DispatchVolumes(std::uint32_t a_count, ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo)
	{
		auto* context = globals::d3d::context;
		ID3D11Buffer* shared[]{ globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
		context->CSSetConstantBuffers(SceneOverlay::kSharedDataSlot, 2, shared);
		context->CSSetConstantBuffers(SceneOverlay::kCameraSlot, 1, &a_camera);
		context->CSSetConstantBuffers(SceneOverlay::kStereoSlot, 1, &a_stereo);
		const auto clusters = ClusteredLighting::GetActiveClusterViews();
		context->CSSetShaderResources(kClusterSlot, static_cast<UINT>(clusters.size()), clusters.data());
		ID3D11SamplerState* sampler = globals::deferred->linearSampler;
		context->CSSetSamplers(0, 1, &sampler);

		ID3D11UnorderedAccessView* nullUAV{};
		ID3D11ShaderResourceView* nullSRVs[2]{};
		const auto dispatch = [&](const Volume& volume, ID3D11UnorderedAccessView* output, ID3D11ShaderResourceView* density) {
			ID3D11Buffer* constants = volume.constants->CB();
			context->CSSetConstantBuffers(kConstantSlot, 1, &constants);
			ID3D11ShaderResourceView* inputs[]{ volume.puffs->SRV(), density };
			context->CSSetShaderResources(0, 2, inputs);
			context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			context->Dispatch(kGridSize[0] / kThreadGroupSize, kGridSize[1] / kThreadGroupSize, volume.layerGroups);
			context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
			context->CSSetShaderResources(0, 2, nullSRVs);
		};
		{
			CS_GPU_PASS("SSPP::SmokeVolume::Density");
			context->CSSetShader(densityCS.get(), nullptr, 0);
			for (const auto& volume : volumes | std::views::take(a_count))
				dispatch(volume, volume.density->uav.get(), nullptr);
		}
		{
			CS_GPU_PASS("SSPP::SmokeVolume::Lighting");
			context->CSSetShader(lightingCS.get(), nullptr, 0);
			ID3D11ShaderResourceView* probes = globals::features::skylighting.GetProbeArraySRV();
			const auto iblTextures = globals::features::ibl.GetDynamicTextures();
			context->CSSetShaderResources(kSkylightingSlot, 1, &probes);
			context->CSSetShaderResources(kIBLSlot, static_cast<UINT>(iblTextures.size()), iblTextures.data());
			for (const auto& volume : volumes | std::views::take(a_count))
				dispatch(volume, volume.lighting->uav.get(), volume.density->srv.get());
			context->CSSetShaderResources(kSkylightingSlot, 1, nullSRVs);
			context->CSSetShaderResources(kIBLSlot, 2, nullSRVs);
		}
		context->CSSetShader(nullptr, nullptr, 0);
	}

	void SmokeVolumes::DrawVolumes(std::uint32_t a_count, ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo)
	{
		CS_GPU_PASS("SSPP::SmokeVolume::Draw");
		if (!overlay.Bind(a_camera, a_stereo))
			return;
		auto* context = globals::d3d::context;
		context->VSSetShader(vertexShader.get(), nullptr, 0);
		context->PSSetShader(pixelShader.get(), nullptr, 0);
		for (const auto& volume : volumes | std::views::take(a_count)) {
			ID3D11Buffer* constants = volume.constants->CB();
			context->VSSetConstantBuffers(kConstantSlot, 1, &constants);
			context->PSSetConstantBuffers(kConstantSlot, 1, &constants);
			ID3D11ShaderResourceView* lighting = volume.lighting->srv.get();
			context->PSSetShaderResources(0, 1, &lighting);
			context->DrawInstanced(kBoxVertices, Util::EyeCount(), 0, 0);
		}
		ID3D11ShaderResourceView* nullSRV{};
		context->PSSetShaderResources(0, 1, &nullSRV);
		SceneOverlay::Unbind();
	}

	void SmokeVolumes::Draw(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo, bool a_sceneGammaTarget)
	{
		drawnVolumes = spreadPuffs = 0;
		if (!Enabled() || !a_camera || !globals::deferred || !globals::game::renderer || !globals::state)
			return;
		// The world pass has already hidden these sprites, so exactly these fires are drawn; the next pick starts a frame later.
		const auto hidden = hiddenSystems.Take(globals::state->frameCount);
		static thread_local std::vector<Fire> drawn;
		drawn.clear();
		const auto next = SelectFires(hidden, drawn);
		if ((drawn.empty() && next.empty()) || !EnsureShaders())
			return;
		hiddenSystems.Pick(next, globals::state->frameCount);
		if (drawn.empty())
			return;
		if (tuning.roofSpread)
			std::ranges::for_each(drawn, [this](Fire& fire) { ApplyRoof(fire); });
		std::erase_if(roofs, [](const Roof& roof) { return globals::state->frameCount - roof.lastFrame > kRoofMemoryFrames; });
		BindSceneShadowResources(globals::d3d::context);
		const bool footprint = globals::features::lightLimitFix.BindShadowResourcesCS();
		std::uint32_t count = 0;
		for (auto& fire : drawn) {
			EnsureVolume(volumes[count]);
			if (Upload(volumes[count], fire, footprint, a_sceneGammaTarget))
				++count;
		}
		if (count) {
			DispatchVolumes(count, a_camera, a_stereo);
			DrawVolumes(count, a_camera, a_stereo);
		}
		if (footprint)
			globals::features::lightLimitFix.UnbindShadowResourcesCS();
		drawnVolumes = count;
	}

	void SmokeVolumes::DrawSettings()
	{
		bool value = Enabled();
		if (ImGui::Checkbox(T("feature.screen_space_physical_particles.smoke_volume.enable", "Volumetric campfire smoke (experimental)"), &value))
			SetEnabled(value);
		Util::AddTooltip(T("feature.screen_space_physical_particles.smoke_volume.enable_tooltip", "Replaces the flat smoke sprites of nearby campfires with a lit 3D volume that drifts with the wind."));
	}

	json SmokeVolumes::Inspect()
	{
		json tracked = json::array();
		{
			std::scoped_lock lock(fireMutex);
			for (const auto& fire : fires) {
				json entry{ { "puffs", fire.puffs.size() }, { "missedFrames", fire.missedFrames }, { "minimum", { fire.minimum.x, fire.minimum.y, fire.minimum.z } },
					{ "maximum", { fire.maximum.x, fire.maximum.y, fire.maximum.z } }, { "voxelSize", { fire.voxelSize.x, fire.voxelSize.y, fire.voxelSize.z } } };
				if (!fire.puffs.empty()) {
					const auto& puff = fire.puffs.front();
					entry["position"] = { puff.center.x, puff.center.y, puff.center.z };
					entry["radius"] = puff.radius;
					entry["opacity"] = puff.opacity;
				}
				tracked.push_back(std::move(entry));
			}
		}
		json found = json::array();
		for (const auto& roof : roofs)
			found.push_back({ { "base", { roof.base.x, roof.base.y, roof.base.z } }, { "columns", roof.map.Columns() }, { "lowest", roof.map.Lowest() }, { "minimum", { roof.minimum.x, roof.minimum.y, roof.minimum.z } }, { "maximum", { roof.maximum.x, roof.maximum.y, roof.maximum.z } } });
		return { { "enabled", Enabled() }, { "drawnVolumes", drawnVolumes }, { "spreadPuffs", spreadPuffs }, { "roofs", std::move(found) }, { "replacedFires", hiddenSystems.Count() }, { "compiling", shaders.Pending() }, { "shadersReady", ShadersReady() }, { "fires", std::move(tracked) },
			{ "tuning", { { "extinctionScale", tuning.extinctionScale }, { "noiseFrequency", tuning.noiseFrequency }, { "erosion", tuning.erosion }, { "churn", tuning.churn }, { "albedo", tuning.albedo }, { "sunScatter", tuning.sunScatter }, { "pointLightScatter", tuning.pointLightScatter }, { "jitter", tuning.jitter }, { "nearFadeDistance", tuning.nearFadeDistance }, { "stepLimit", tuning.stepLimit }, { "roofSpread", tuning.roofSpread } } } };
	}

	void SmokeVolumes::Tune(const json& a_values)
	{
		if (const auto found = a_values.find("enabled"); found != a_values.end() && found->is_boolean())
			SetEnabled(found->get<bool>());
		if (const auto found = a_values.find("roofSpread"); found != a_values.end() && found->is_boolean())
			tuning.roofSpread = found->get<bool>();
		ClampInto(a_values, "extinctionScale", tuning.extinctionScale, 0.0F, 20.0F);
		ClampInto(a_values, "noiseFrequency", tuning.noiseFrequency, 0.0F, 1.0F);
		ClampInto(a_values, "erosion", tuning.erosion, 0.0F, 1.0F);
		ClampInto(a_values, "churn", tuning.churn, 0.0F, 5.0F);
		ClampInto(a_values, "jitter", tuning.jitter, 0.0F, 1.0F);
		ClampInto(a_values, "nearFadeDistance", tuning.nearFadeDistance, 0.0F, kMaximumNearFadeDistance);
		ClampInto(a_values, "albedo", tuning.albedo, 0.0F, 1.0F);
		ClampInto(a_values, "sunScatter", tuning.sunScatter, 0.0F, 5.0F);
		ClampInto(a_values, "pointLightScatter", tuning.pointLightScatter, 0.0F, 5.0F);
		if (const auto found = a_values.find("stepLimit"); found != a_values.end() && found->is_number_integer())
			tuning.stepLimit = static_cast<std::uint32_t>(std::clamp(found->get<int>(), 1, 128));
	}
}
