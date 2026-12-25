#include "FlameCards.h"

#include "Features/Effects11.h"
#include "Features/IBL.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/DevBenchArgs.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/LiveParticles.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/MainView.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/SceneFog.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/SceneShadowBindings.h"
#include "Globals.h"
#include "GpuPass.h"
#include "State.h"
#include "Utils/ActorUtils.h"
#include "Utils/Game.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		constexpr auto kShaderPath = L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Flames\\FlameCards.hlsl";
		constexpr UINT kCardVertices = 18;
		constexpr UINT kConstantSlot = 4;
		// Keeps pictures sharp on cards seen at an angle.
		constexpr UINT kPictureAnisotropy = 8;
		// Turns a particle's random lifespan into an unrelated direction for its cards.
		constexpr float kFacingPerLifespan = 1000.0F;

		Flames::DistanceFade ReadFade(const RE::NiParticleSystem& a_system)
		{
			const auto distances = std::bit_cast<std::array<std::uint16_t, 4>>(a_system.GetParticlesRuntimeData().unk160);
			return { static_cast<float>(distances[0]), static_cast<float>(distances[1]), static_cast<float>(distances[2]), static_cast<float>(distances[3]) };
		}
	}

	FlameCards::FlameCards() = default;
	FlameCards::~FlameCards() = default;
	FlameCards& FlameCards::GetSingleton() noexcept
	{
		static FlameCards instance;
		return instance;
	}

	bool FlameCards::Observe(RE::NiParticleSystem& a_system)
	{
		FlameMaterial material;
		if (!Enabled() || !FlameMaterial::Read(a_system, material))
			return false;
		const auto* data = FindReadableParticles(a_system);
		if (!data)
			return false;

		static thread_local std::vector<Flame> live;
		live.clear();
		const auto& particles = data->GetParticlesRuntimeData();
		VisitLiveParticles(a_system, *data, [&](const LiveParticle& particle) {
			const auto tint = particles.color && material.usesParticleColor ? particles.color[particle.index] : RE::NiColorA{ 1, 1, 1, 1 };
			const float4 color = material.tint * float4{ tint.red, tint.green, tint.blue, tint.alpha };
			const float angle = particles.rotationAngles ? particles.rotationAngles[particle.index] : 0.0F;
			if (!std::isfinite(color.x + color.y + color.z + color.w) || color.w <= 0.0F || !std::isfinite(angle) || !Util::IsFinite(particle.velocity))
				return true;
			const float facing = particle.lifespan * kFacingPerLifespan;
			auto& flame = live.emplace_back(Flame{ .center = Util::ToFloat3(particle.center), .radius = particle.radius, .color = color });
			flame.color.w = std::min(color.w, 1.0F);
			flame.turn = { std::cos(angle), std::sin(angle) };
			flame.facing = { std::cos(facing), std::sin(facing) };
			flame.velocity = Util::ToFloat3(particle.velocity);
			if (particles.subTextureOffsetsCount) {
				const auto& frame = particles.subtextureOffsets[std::min<std::uint32_t>(particles.textureIndices[particle.index], particles.subTextureOffsetsCount - 1)];
				flame.frame = { frame.red, frame.green, frame.blue, frame.alpha };
			}
			return live.size() < kBufferFlames;
		});

		std::scoped_lock lock(systemMutex);
		auto system = std::ranges::find(systems, &a_system, &System::geometry);
		if (system == systems.end()) {
			if (live.empty() || systems.size() >= kMaximumSystems)
				return false;
			system = systems.insert(systems.end(), System{ &a_system });
		}
		system->material = std::move(material);
		system->fade = ReadFade(a_system);
		system->flames.assign(live.begin(), live.end());
		system->missedFrames = 0;
		return true;
	}

	bool FlameCards::HasWork()
	{
		if (!Enabled())
			return false;
		std::scoped_lock lock(systemMutex);
		return !systems.empty();
	}

	bool FlameCards::Replaces(const RE::BSGeometry* a_geometry) noexcept
	{
		return Enabled() && globals::state->inWorld && hiddenSystems.Skip(a_geometry, globals::state->frameCount);
	}

	void FlameCards::Reset()
	{
		std::scoped_lock lock(systemMutex);
		systems.clear();
	}

	bool FlameCards::ShadersReady() const noexcept
	{
		return vertexShader && pixelShader;
	}

	void FlameCards::QueueShaders(Util::AsyncShaderSet& a_set)
	{
		a_set.Add<ID3D11VertexShader>(vertexShader, kShaderPath, { { "VSHADER", "" } }, "VSMain");
		Util::AsyncShaderSet::Defines defines{ { "PSHADER", "" } };
		if (globals::features::effects11.loaded)
			defines.emplace_back("EFFECTS11", "");
		AppendSceneLightDefines(defines);
		a_set.Add<ID3D11PixelShader>(pixelShader, kShaderPath, std::move(defines), "PSMain");
	}

	bool FlameCards::EnsureResources()
	{
		if (recompileRequested.exchange(false, std::memory_order_relaxed))
			shaders.Cancel();
		shaders.Update([this](Util::AsyncShaderSet& a_set) { QueueShaders(a_set); });
		if (!ShadersReady())
			return false;
		if (!flameBuffer) {
			flameBuffer = std::make_unique<StructuredBuffer>(StructuredBufferDesc<Flame>(kBufferFlames), kBufferFlames, "SSPP::FlameCards::Flames");
			flameBuffer->CreateSRV();
			constantBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Constants>(), "SSPP::FlameCards::Constants");
			D3D11_SAMPLER_DESC sampling{};
			sampling.Filter = D3D11_FILTER_ANISOTROPIC;
			sampling.AddressU = sampling.AddressV = sampling.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sampling.MaxAnisotropy = kPictureAnisotropy;
			sampling.MaxLOD = D3D11_FLOAT32_MAX;
			DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&sampling, pictureSampler.put()));
			Util::SetResourceName(pictureSampler.get(), "SSPP::FlameCards::PictureSampler");
		}
		return true;
	}

	void FlameCards::AddBatch(const System& a_system, const float3& a_eye, float a_distance)
	{
		const auto first = flames.size();
		for (const auto& flame : a_system.flames) {
			const float fade = a_system.fade.At(float3::Distance(flame.center, a_eye));
			if (fade > 0.0F && flames.size() < kBufferFlames)
				flames.emplace_back(flame).color.w *= fade;
		}
		if (flames.size() == first)
			return;
		std::sort(flames.begin() + first, flames.end(), [&a_eye](const Flame& a, const Flame& b) {
			return float3::DistanceSquared(a.center, a_eye) > float3::DistanceSquared(b.center, a_eye);
		});
		batches.push_back({ a_system.material, static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(flames.size() - first), a_distance });
	}

	FlameCards::Systems FlameCards::Collect(const Systems& a_hidden)
	{
		MainView view;
		if (!MainView::Read(view, 0.0F))
			return {};
		const auto eye = view.Center();
		static thread_local std::vector<Flames::Candidate<RE::BSGeometry>> candidates;
		candidates.clear();
		{
			std::scoped_lock lock(systemMutex);
			ReplacedSprites::AgeTracked(systems, IsTimeStopped());
			for (const auto& system : systems) {
				if (system.flames.empty())
					continue;
				float nearest = std::numeric_limits<float>::max();
				for (const auto& flame : system.flames)
					nearest = std::min(nearest, float3::Distance(flame.center, eye));
				const bool hidden = std::ranges::contains(a_hidden, system.geometry);
				if (hidden)
					AddBatch(system, eye, nearest);
				candidates.push_back({ system.geometry, nearest, static_cast<std::uint32_t>(system.flames.size()), hidden });
			}
		}
		std::ranges::sort(batches, std::ranges::greater{}, &Batch::distance);
		return Flames::PickSystems(candidates, kMaximumDistance, kFlameBudget);
	}

	void FlameCards::DrawBatches(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo, bool a_sceneGammaTarget)
	{
		CS_GPU_PASS("SSPP::FlameCards::Draw");
		if (!overlay.Bind(a_camera, a_stereo))
			return;
		flameBuffer->UpdatePartial(flames.data(), flames.size() * sizeof(Flame));
		const auto fog = SceneFog::Read();
		auto* context = globals::d3d::context;
		BindSceneShadowResources(context);
		if (globals::features::ibl.loaded)
			globals::features::ibl.BindDynamicTextures(context);
		context->VSSetShader(vertexShader.get(), nullptr, 0);
		context->PSSetShader(pixelShader.get(), nullptr, 0);
		ID3D11Buffer* constants = constantBuffer->CB();
		context->VSSetConstantBuffers(kConstantSlot, 1, &constants);
		context->PSSetConstantBuffers(kConstantSlot, 1, &constants);
		ID3D11ShaderResourceView* flameView = flameBuffer->SRV();
		context->VSSetShaderResources(0, 1, &flameView);
		ID3D11SamplerState* sampler = pictureSampler.get();
		context->PSSetSamplers(0, 1, &sampler);
		for (const auto& batch : batches) {
			const auto& material = batch.material;
			constantBuffer->Update(Constants{ .firstFlame = batch.firstFlame, .paletteFlags = material.paletteFlags, .colorScale = material.colorScale, .softDepth = material.softDepth, .nearFadeDistance = nearFadeDistance, .sceneGammaTarget = a_sceneGammaTarget ? 1U : 0U, .additive = material.isAdditive ? 1U : 0U, .stretchFlags = material.stretch.flags, .stretch = { material.stretch.aspect, material.stretch.fastAspect, material.stretch.startSpeed, material.stretch.endSpeed }, .fogParameters = fog.parameters, .fogNear = fog.nearColor, .fogFar = fog.farColor, .emittance = material.emittance, .lightingInfluence = material.lightingInfluence });
			ID3D11ShaderResourceView* textures[]{ material.picture.get(), material.palette.get() };
			context->PSSetShaderResources(0, 2, textures);
			context->DrawInstanced(kCardVertices, batch.flameCount * Util::EyeCount(), 0, 0);
		}
		ID3D11ShaderResourceView* nullSRVs[2]{};
		context->VSSetShaderResources(0, 1, nullSRVs);
		context->PSSetShaderResources(0, 2, nullSRVs);
		SceneOverlay::Unbind();
	}

	void FlameCards::Draw(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo, bool a_sceneGammaTarget)
	{
		flames.clear();
		batches.clear();
		drawnSystems = 0;
		if (!Enabled() || !a_camera || !globals::deferred || !globals::game::renderer || !globals::state)
			return;
		// The world pass has already hidden these sprites, so exactly these systems are drawn; the next pick starts a frame later.
		const auto next = Collect(hiddenSystems.Take(globals::state->frameCount));
		if ((!batches.empty() || !next.empty()) && EnsureResources()) {
			hiddenSystems.Pick(next, globals::state->frameCount);
			if (!batches.empty())
				DrawBatches(a_camera, a_stereo, a_sceneGammaTarget);
			drawnSystems = batches.size();
		}
		batches.clear();
	}

	void FlameCards::DrawSettings()
	{
		bool value = Enabled();
		if (ImGui::Checkbox(T("feature.screen_space_physical_particles.flame_cards.enable", "3D flames (experimental)"), &value))
			SetEnabled(value);
		Util::AddTooltip(T("feature.screen_space_physical_particles.flame_cards.enable_tooltip", "Campfire and torch flames stand still in the world instead of turning with your view. Uses the flame textures you have installed. Forges, braziers and other fires made of flat flame sheets keep the game's flames."));
	}

	json FlameCards::Inspect()
	{
		json tracked = json::array();
		{
			std::scoped_lock lock(systemMutex);
			for (const auto& system : systems) {
				const auto& fade = system.fade;
				json entry{ { "flames", system.flames.size() }, { "missedFrames", system.missedFrames }, { "fadeDistances", { fade.farEnd, fade.farStart, fade.nearEnd, fade.nearStart } },
					{ "colorScale", system.material.colorScale }, { "softDepth", system.material.softDepth }, { "paletteFlags", system.material.paletteFlags }, { "additive", system.material.isAdditive },
					{ "emittance", { system.material.emittance.x, system.material.emittance.y, system.material.emittance.z } }, { "lightingInfluence", system.material.lightingInfluence },
					{ "stretch", { system.material.stretch.flags, system.material.stretch.aspect, system.material.stretch.fastAspect, system.material.stretch.startSpeed, system.material.stretch.endSpeed } } };
				if (!system.flames.empty()) {
					const auto& flame = system.flames.front();
					entry["position"] = { flame.center.x, flame.center.y, flame.center.z };
					entry["radius"] = flame.radius;
					entry["color"] = { flame.color.x, flame.color.y, flame.color.z, flame.color.w };
				}
				tracked.push_back(std::move(entry));
			}
		}
		return { { "enabled", Enabled() }, { "drawnSystems", drawnSystems }, { "drawnFlames", flames.size() }, { "replacedSystems", hiddenSystems.Count() }, { "compiling", shaders.Pending() }, { "shadersReady", ShadersReady() },
			{ "nearFadeDistance", nearFadeDistance }, { "systems", std::move(tracked) } };
	}

	void FlameCards::Tune(const json& a_values)
	{
		if (const auto found = a_values.find("enabled"); found != a_values.end() && found->is_boolean())
			SetEnabled(found->get<bool>());
		ClampInto(a_values, "nearFadeDistance", nearFadeDistance, 0.0F, kMaximumNearFadeDistance);
	}
}
