#include "NativeParticles.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/SettingsUI.h"

#include "Deferred.h"
#if defined(ENABLE_EFFECTS11)
#	include "Features/Effects11.h"
#endif
#include "Features/ExponentialHeightFog.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"

namespace ScreenSpacePhysicalParticles
{
	class NativeParticles::Renderer final : public Core::IParticleRenderer
	{
	public:
		Renderer(NativeParticles& owner) :
			owner(owner) {}
		bool IsReady() const noexcept override
		{
			return owner.IsReady() && std::ranges::any_of(owner.slots, [](const auto& slot) { return slot.ready; });
		}
		void Prepare(const Core::ParticleRenderContext& context) override { owner.Prepare(context); }
		void Draw(const Core::ParticleRenderContext& context) override { owner.Draw(context); }

	private:
		NativeParticles& owner;
	};

	NativeParticles::NativeParticles() { physicsLookup.reserve(Native::kPhysicsLimit); }
	NativeParticles::~NativeParticles() = default;
	NativeParticles& NativeParticles::GetSingleton()
	{
		static NativeParticles instance;
		return instance;
	}

	void NativeParticles::Reset()
	{
		StopAccepting();
		std::scoped_lock lock(inboxMutex);
		pendingCount = 0;
		uploadCount = 0;
		uploadQueued = false;
		for (auto& slot : slots) slot.lease.pins = 0;
		for (auto& slot : physicsSlots) slot.lease.pins = 0;
	}

	void NativeParticles::ClearShaderCache()
	{
		StopAccepting();
		initializeShader = nullptr;
		vertexShader = nullptr;
		pixelShader = nullptr;
		binCountShader = nullptr;
		binPrefixShader = nullptr;
		binScatterShader = nullptr;
	}

	bool NativeParticles::IsReady() const noexcept
	{
		if (!globals::features::screenSpacePhysicalParticles.IsEnabled())
			return false;
		return initializeShader && vertexShader && pixelShader && binCountShader && binPrefixShader && binScatterShader && importBuffer && constants &&
		       blend[0] && blend[1] && blend[2] && blend[3] && depth && rasterizer &&
		       std::ranges::all_of(samplers, [](const auto& sampler) { return bool(sampler); });
	}

	void NativeParticles::SetupGraphics()
	{
		if (!constants)
			constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc(64), "SSPP.NativeFrame");
		if (!importBuffer) {
			auto buffer = std::make_unique<Buffer>(StructuredBufferDesc<Particle>(Native::kPendingLimit, false, true), nullptr, "SSPP.NativeImports");
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_UNKNOWN;
			view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			view.Buffer.NumElements = Native::kPendingLimit;
			buffer->CreateSRV(view);
			importBuffer = std::move(buffer);
		}
		for (unsigned i = 0; i < 4; ++i)
			if (!blend[i]) {
				D3D11_BLEND_DESC desc{};
				auto& target = desc.RenderTarget[0];
				target.BlendEnable = true;
				target.SrcBlend = (i & 1) ? D3D11_BLEND_ONE : D3D11_BLEND_SRC_ALPHA;
				target.DestBlend = (i & 2) ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_ONE;
				target.BlendOp = D3D11_BLEND_OP_ADD;
				target.SrcBlendAlpha = D3D11_BLEND_ZERO;
				target.DestBlendAlpha = D3D11_BLEND_ONE;
				target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
				target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
				DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&desc, blend[i].put()));
				Util::SetResourceName(blend[i].get(), std::format("SSPP.NativeBlend{}", i).c_str());
			}
		if (!depth) {
			D3D11_DEPTH_STENCIL_DESC desc{};
			desc.DepthEnable = true;
			desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
			desc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
			DX::ThrowIfFailed(globals::d3d::device->CreateDepthStencilState(&desc, depth.put()));
			Util::SetResourceName(depth.get(), "SSPP.NativeDepth");
		}
		if (!rasterizer) {
			D3D11_RASTERIZER_DESC desc{};
			desc.FillMode = D3D11_FILL_SOLID;
			desc.CullMode = D3D11_CULL_NONE;
			desc.DepthClipEnable = true;
			DX::ThrowIfFailed(globals::d3d::device->CreateRasterizerState(&desc, rasterizer.put()));
			Util::SetResourceName(rasterizer.get(), "SSPP.NativeRasterizer");
		}
		for (unsigned mode = 0; mode < samplers.size(); ++mode) {
			if (samplers[mode])
				continue;
			D3D11_SAMPLER_DESC desc{};
			desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			desc.AddressU = (mode & 2) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
			desc.AddressV = (mode & 1) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
			desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			desc.MaxLOD = D3D11_FLOAT32_MAX;
			DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&desc, samplers[mode].put()));
			Util::SetResourceName(samplers[mode].get(), std::format("SSPP.NativeSampler{}", mode).c_str());
		}
		if (!initializeShader)
			initializeShader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
				L"Data\\Shaders\\ScreenSpacePhysicalParticles\\NativeParticles\\NativeParticleNewbornCS.hlsl", {}, "cs_5_0", "InitializeMain")));
		for (auto [shader, entry] : { std::pair{ &binCountShader, "CountMain" }, { &binPrefixShader, "PrefixMain" }, { &binScatterShader, "ScatterMain" } })
			if (!*shader)
				shader->attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
					L"Data\\Shaders\\ScreenSpacePhysicalParticles\\NativeParticles\\NativeParticleBinCS.hlsl", {}, "cs_5_0", entry)));
		if (!vertexShader)
			vertexShader.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(
				L"Data\\Shaders\\ScreenSpacePhysicalParticles\\NativeParticles\\NativeParticleRender.hlsl", { { "VSHADER", "" } }, "vs_5_0", "VSMain")));
		if (!pixelShader) {
			std::vector<std::pair<const char*, const char*>> defines{ { "PSHADER", "" } };
			if (globals::features::exponentialHeightFog.loaded)
				defines.emplace_back("EXP_HEIGHT_FOG", "");
#if defined(ENABLE_EFFECTS11)
			if (globals::features::effects11.loaded)
				defines.emplace_back("EFFECTS11", "");
#endif
			pixelShader.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(
				L"Data\\Shaders\\ScreenSpacePhysicalParticles\\NativeParticles\\NativeParticleRender.hlsl",
				defines, "ps_5_0", "PSMain")));
		}
	}

	void NativeParticles::RegisterSlot(unsigned index)
	{
		using namespace Core;
		auto& slot = slots[index];
		auto& runtime = ParticleRuntime::GetSingleton();
		if (!renderer)
			renderer = std::make_unique<Renderer>(*this);
		RenderClassDesc render{};
		render.name = "NativeParticles";
		render.drawOrder = 350;
		render.stage = ParticleRenderStage::kPostWorld;
		const auto& material = slot.material;
		struct alignas(16) MaterialConstants
		{
			std::array<unsigned, 4> header;
			Material material;
		};
		if (!slot.constants)
			slot.constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc(sizeof(MaterialConstants)), "SSPP.NativeMaterial");
		slot.constants->Update(MaterialConstants{ { index, 0, 0, material.alphaBlend }, material });
		const float minimumAspect = (material.billboardFlags & 2U) ?
		                                std::min(material.aspectRatio, material.speedAspect) :
		                                material.aspectRatio;
		cullRadiusScale = std::max(cullRadiusScale, material.maximumScale * std::hypot(1.0F,
																				material.billboardFlags ? 1.0F / minimumAspect : 1.0F));
		render.cullRadiusScale = cullRadiusScale;
		render.preparationThreads = 256;
		render.preparationProfilerName = "SSPP::NativeParticleBatch";
		render.drawProfilerName = "SSPP::NativeParticleRender";
		renderClass = runtime.RegisterRenderer("NativeParticles", render, renderer.get());
		std::scoped_lock lock(inboxMutex);
		slot.ready = renderClass != kInvalidRoute;
	}

	void NativeParticles::RegisterPhysics(unsigned index)
	{
		using namespace Core;
		auto& slot = physicsSlots[index];
		auto& runtime = ParticleRuntime::GetSingleton();
		auto profile = slot.profile;
		profile.restitution = 0.35F;
		profile.friction = 0.25F;
		profile.surfaceOffset = 0.1F;
		profile.collisionMask = static_cast<unsigned>(CollisionChannel::kWorldSolid) | static_cast<unsigned>(CollisionChannel::kWater);
		profile.queryPolicy = static_cast<unsigned>(CollisionQueryPolicy::kRadialDepth) |
		                      static_cast<unsigned>(CollisionQueryPolicy::kSolidHeightField) | static_cast<unsigned>(CollisionQueryPolicy::kWaterHeightField);
		profile.simulationClass = static_cast<unsigned>(SimulationClass::kWorldWater);
		const auto id = runtime.RegisterSimulationProfile(std::format("NativeParticles.Physics.{}", index), profile);
		if (id == kInvalidRoute)
			return;
		CollisionRuleGPU rule{};
		rule.response = static_cast<unsigned>(CollisionResponse::kBounce);
		rule.collisionRadiusScale = 0.25F;
		runtime.SetCollisionRule(id, CollisionChannel::kWater, rule);
		if (profile.turbulenceAcceleration > 0.0F) {
			profile.turbulenceAcceleration = 0.0F;
			const auto contactID = runtime.RegisterSimulationProfile(std::format("NativeParticles.Contact.{}", index), profile);
			if (contactID == kInvalidRoute)
				return;
			runtime.SetCollisionRule(contactID, CollisionChannel::kWorldSolid, rule);
			runtime.SetCollisionRule(contactID, CollisionChannel::kWater, rule);
			rule.nextSimulationProfileID = contactID;
		}
		runtime.SetCollisionRule(id, CollisionChannel::kWorldSolid, rule);
		std::scoped_lock lock(inboxMutex);
		slot.id = id;
		slot.ready = true;
	}

	void NativeParticles::Update(bool running)
	{
		if (!HooksInstalled() || !Enabled()) {
			accepting.store(false, std::memory_order_release);
			return;
		}
		auto& runtime = Core::ParticleRuntime::GetSingleton();
		if (!runtime.Ready()) {
			accepting.store(false);
			return;
		}
		if (feature == Core::kInvalidRoute) {
			feature = runtime.RegisterFeature("NativeParticles");
			initializer = runtime.RegisterNewbornInitializer("NativeParticles", { "NativeParticles", "SSPP::NativeParticleImport" }, this);
		}
		if (feature == Core::kInvalidRoute || initializer == Core::kInvalidRoute)
			return;
		SetupGraphics();
		accepting.store(running && Enabled() && IsReady(), std::memory_order_release);
		std::array<unsigned, Native::kMaterialLimit> newMaterials;
		std::array<unsigned, Native::kPhysicsLimit> newPhysics;
		std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> retired;
		unsigned materialCount = 0, physicsCount = 0;
		{
			std::unique_lock lock(inboxMutex, std::try_to_lock);
			if (!lock.owns_lock())
				return;
			simulationClock = runtime.SimulatedSeconds();
			for (unsigned i = 0; i < materialSpan; ++i) {
				auto& slot = slots[i];
				if (slot.occupied && slot.lease.Reusable(simulationClock)) {
					retired.push_back(std::move(slot.texture));
					retired.push_back(std::move(slot.palette));
					slot.textureName.clear();
					slot.ready = slot.occupied = false;
					++recycledMaterials;
				}
				if (slot.occupied && !slot.ready)
					newMaterials[materialCount++] = i;
			}
			for (unsigned i = 0; i < physicsSpan; ++i) {
				auto& slot = physicsSlots[i];
				if (slot.occupied && slot.lease.Reusable(simulationClock)) {
					slot.ready = slot.occupied = false;
					const auto [first, end] = physicsLookup.equal_range(slot.hash);
					for (auto it = first; it != end; ++it)
						if (it->second == i) {
							physicsLookup.erase(it);
							break;
						}
					++recycledPhysics;
				}
				if (slot.occupied && !slot.ready)
					newPhysics[physicsCount++] = i;
			}
			while (materialSpan && !slots[materialSpan - 1].occupied) --materialSpan;
			while (physicsSpan && !physicsSlots[physicsSpan - 1].occupied) --physicsSpan;
			if (running && !uploadCount && pendingCount) {
				uploadCount = pendingCount;
				std::copy_n(pending.begin(), uploadCount, upload.begin());
				pendingCount = 0;
			}
		}
		for (unsigned i = 0; i < materialCount; ++i) RegisterSlot(newMaterials[i]);
		for (unsigned i = 0; i < physicsCount; ++i) RegisterPhysics(newPhysics[i]);
		if (!running || !IsReady() || !uploadCount || uploadQueued)
			return;
		for (unsigned i = 0; i < uploadCount; ++i)
			if (!slots[upload[i].material].ready || !physicsSlots[upload[i].physics].ready)
				return;
		if (particleTemplate == Core::kInvalidRoute) {
			Core::ParticleTemplateGPU desc{};
			desc.simulationProfile = physicsSlots[upload[0].physics].id;
			desc.renderClass = renderClass;
			desc.customInitialization = initializer;
			desc.lifecyclePhase = static_cast<unsigned>(Core::LifecyclePhase::kDynamic);
			particleTemplate = runtime.RegisterParticleTemplate("NativeParticles.Import", desc);
			if (particleTemplate == Core::kInvalidRoute)
				return;
		}
		Core::BurstRequestGPU request{};
		request.origin = float3{ upload[0].positionAge.x, upload[0].positionAge.y, upload[0].positionAge.z };
		request.ownerFeature = feature;
		request.particleTemplate = particleTemplate;
		request.count = uploadCount;
		request.lifetime.range = float2{ 1, 1 };
		request.radius.range = float2{ 1, 1 };
		request.opacity.range = float2{ 1, 1 };
		D3D11_MAPPED_SUBRESOURCE mapped{};
		DX::ThrowIfFailed(globals::d3d::context->Map(importBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
		auto* records = static_cast<Particle*>(mapped.pData);
		for (unsigned i = 0; i < uploadCount; ++i) {
			auto record = upload[i];
			record.physics = physicsSlots[record.physics].id;
			record.renderClass = renderClass;
			records[i] = record;
		}
		globals::d3d::context->Unmap(importBuffer->resource.get(), 0);
		uploadQueued = runtime.QueueBurst(request);
	}

	void NativeParticles::Dispatch(const Core::NewbornInitializationContext& context)
	{
		if (!IsReady() || !uploadCount || !uploadQueued)
			return;
		const std::array<unsigned, 4> header{ 0, 0, initializer, uploadCount };
		constants->Update(header);
		ID3D11Buffer* buffers[]{ context.frameConstants, context.collisionConstants,
			context.emitterConstants, context.lifecycleConstants, constants->CB() };
		ID3D11ShaderResourceView* inputs[]{ context.frameRequests, context.emissionChunks, context.freeIDs,
			context.particleTemplates, context.radialDepth, context.solidHeight, context.waterHeight,
			context.routeDescriptors, context.simulationProfiles, importBuffer->srv.get() };
		ID3D11UnorderedAccessView* outputs[]{ context.positionAge, context.velocityLifetime, context.appearance,
			context.metadata, context.contactData, context.routeArena, context.auxiliaryState, context.counters };
		context.context->CSSetShaderResources(0, 10, inputs);
		context.context->CSSetUnorderedAccessViews(0, 8, outputs, nullptr);
		context.context->CSSetConstantBuffers(0, 5, buffers);
		context.context->CSSetConstantBuffers(12, 1, &context.gamePerFrameConstants);
		context.context->CSSetShader(initializeShader.get(), nullptr, 0);
		context.context->DispatchIndirect(context.dispatchArguments, context.dispatchArgumentOffset);
		ID3D11ShaderResourceView* nullView{};
		context.context->CSSetShaderResources(9, 1, &nullView);
		std::scoped_lock lock(inboxMutex);
		const double now = Core::ParticleRuntime::GetSingleton().SimulatedSeconds();
		for (unsigned i = 0; i < uploadCount; ++i) {
			const auto& particle = upload[i];
			const float remaining = particle.velocityLifetime.w - particle.positionAge.w;
			slots[particle.material].lease.Submit(now, remaining);
			physicsSlots[particle.physics].lease.Submit(now, remaining);
		}
		uploadCount = 0;
		uploadQueued = false;
	}

	void NativeParticles::Draw(const Core::ParticleRenderContext& context)
	{
		if (!IsReady() || !globals::deferred || !globals::game::renderer || !globals::game::graphicsState)
			return;
		auto* dc = context.context;
		auto& game = *globals::game::renderer;
		ID3D11RenderTargetView* target = Util::AsReal(game.GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[0]].RTV);
		auto& mainDepth = game.GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		if (!target || !mainDepth.readOnlyViews[0] || !mainDepth.depthSRV)
			return;
		dc->OMSetRenderTargets(1, &target, Util::AsReal(mainDepth.readOnlyViews[0]));
		const auto resolution = Util::ConvertToDynamic(globals::state->screenSize,
			true);
		const D3D11_VIEWPORT viewport{ 0, 0, resolution.x, resolution.y, 0, 1 };
		dc->RSSetViewports(1, &viewport);
		dc->RSSetState(rasterizer.get());
		dc->OMSetDepthStencilState(depth.get(), 0);
		struct alignas(16) FrameConstants
		{
			std::array<unsigned, 4> header;
			float4 fogParameters{}, fogNear{}, fogFar{};
		};
		FrameConstants data{ { context.particleCapacity, debugQuads ? 1U : 0U, context.sceneGammaTarget ? 1U : 0U, 0 } };
		if (auto* node = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr) {
			if (const auto& fog = node->GetRuntimeData().fogProperty) {
				const float range = std::max(fog->farDistance - fog->nearDistance, 1.0F);
				data.fogParameters = float4{ fog->nearDistance / range, 1.0F / range, fog->power, fog->clamp };
				data.fogNear = float4{ fog->nearColor.red, fog->nearColor.green, fog->nearColor.blue, 0 };
				data.fogFar = float4{ fog->farColor.red, fog->farColor.green, fog->farColor.blue, 0 };
			}
		}
		constants->Update(data);
		ID3D11Buffer* cb = constants->CB();
		dc->VSSetConstantBuffers(7, 1, &cb);
		dc->PSSetConstantBuffers(7, 1, &cb);
		ID3D11Buffer* shared = globals::state->sharedDataCB->CB();
		dc->PSSetConstantBuffers(5, 1, &shared);
		ID3D11Buffer* features = globals::state->featureDataCB->CB();
		dc->PSSetConstantBuffers(6, 1, &features);
		dc->VSSetConstantBuffers(12, 1, &context.gamePerFrameConstants);
		dc->PSSetConstantBuffers(12, 1, &context.gamePerFrameConstants);
		ID3D11ShaderResourceView* views[]{ context.positionAge, context.velocityLifetime, context.appearance,
			context.contactData, nullptr, materialVisibleIDs->srv.get(), context.auxiliaryState, materialBins->srv.get() };
		dc->VSSetShaderResources(0, 8, views);
		auto* mainDepthSRV = Util::AsReal(mainDepth.depthSRV);
		dc->PSSetShaderResources(2, 1, &mainDepthSRV);
		ID3D11SamplerState* paletteSampler = samplers[0].get();
		dc->PSSetSamplers(1, 1, &paletteSampler);
		if (globals::features::exponentialHeightFog.loaded)
			globals::features::exponentialHeightFog.BindIntegratedLightScattering();
		dc->IASetInputLayout(nullptr);
		ID3D11Buffer* vertexBuffer{};
		UINT zero{};
		dc->IASetVertexBuffers(0, 1, &vertexBuffer, &zero, &zero);
		dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		dc->VSSetShader(vertexShader.get(), nullptr, 0);
		dc->PSSetShader(pixelShader.get(), nullptr, 0);
		for (unsigned index = 0; index < slots.size(); ++index) {
			const auto& slot = slots[index];
			if (!slot.ready)
				continue;
			const auto& material = slot.material;
			dc->OMSetBlendState(blend[material.alphaBlend * 2 + material.sourceOne].get(), nullptr, 0xFFFFFFFFU);
			ID3D11Buffer* materialCB = slot.constants->CB();
			dc->VSSetConstantBuffers(4, 1, &materialCB);
			dc->PSSetConstantBuffers(4, 1, &materialCB);
			ID3D11ShaderResourceView* textures[]{ slot.texture.get(), slot.palette.get() };
			dc->PSSetShaderResources(0, 2, textures);
			ID3D11SamplerState* sampler = samplers[material.clampMode].get();
			dc->PSSetSamplers(0, 1, &sampler);
			dc->DrawInstancedIndirect(materialDrawArgs->resource.get(), index * sizeof(D3D11_DRAW_INSTANCED_INDIRECT_ARGS));
		}
	}

	void NativeParticles::Prepare(const Core::ParticleRenderContext& context)
	{
		auto* dc = context.context;
		const auto create = [](unsigned count, bool indirect, const char* name) {
			auto desc = StructuredBufferDesc<unsigned>(count, true, false);
			if (indirect) {
				desc.StructureByteStride = 0;
				desc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
				desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			}
			auto buffer = std::make_unique<Buffer>(desc, nullptr, name);
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srv.Buffer.NumElements = count;
			if (!indirect)
				buffer->CreateSRV(srv);
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uav.Buffer.NumElements = count;
			if (indirect) {
				uav.Format = DXGI_FORMAT_R32_TYPELESS;
				uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			}
			buffer->CreateUAV(uav);
			return buffer;
		};
		if (!materialVisibleIDs || materialVisibleIDs->desc.ByteWidth != context.particleCapacity * sizeof(unsigned))
			materialVisibleIDs = create(context.particleCapacity, false, "SSPP.NativeVisibleIDs");
		if (!materialBins)
			materialBins = create(Native::kMaterialLimit * 2, false, "SSPP.NativeBins");
		if (!materialDrawArgs)
			materialDrawArgs = create(Native::kMaterialLimit * 4, true, "SSPP.NativeDrawArgs");
		const unsigned zero[4]{};
		dc->ClearUnorderedAccessViewUint(materialBins->uav.get(), zero);
		constants->Update(std::array<unsigned, 4>{ context.visibleSegmentBase, context.particleCapacity, context.renderClass, Native::kMaterialLimit });
		ID3D11Buffer* cb = constants->CB();
		dc->CSSetConstantBuffers(4, 1, &cb);
		ID3D11ShaderResourceView* inputs[]{ context.visibleParticleIDs, context.auxiliaryState, context.counters };
		dc->CSSetShaderResources(0, 3, inputs);
		ID3D11UnorderedAccessView* outputs[]{ materialBins->uav.get(), materialDrawArgs->uav.get(), materialVisibleIDs->uav.get() };
		dc->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
		dc->CSSetShader(binCountShader.get(), nullptr, 0);
		context.DispatchPreparation();
		dc->CSSetShader(binPrefixShader.get(), nullptr, 0);
		dc->Dispatch(1, 1, 1);
		dc->CSSetShader(binScatterShader.get(), nullptr, 0);
		context.DispatchPreparation();
		ID3D11UnorderedAccessView* nulls[3]{};
		dc->CSSetUnorderedAccessViews(0, 3, nulls, nullptr);
	}

	void NativeParticles::DrawSettings()
	{
		bool value = Enabled();
		ImGui::BeginDisabled(!HooksInstalled());
		if (ImGui::Checkbox(T("feature.screen_space_physical_particles.native.enable", "Import native particles (experimental)"), &value))
			SetEnabled(value);
		ImGui::EndDisabled();
		Util::AddTooltip(T("feature.screen_space_physical_particles.native.enable_tooltip", "Transfers supported NIF particles to SSPP with world and water collision. Unsupported effects stay native."));
		float multiplier = LifetimeMultiplier();
		if (ImGui::SliderFloat(T("feature.screen_space_physical_particles.native.lifetime", "Lifetime multiplier"), &multiplier, Native::kMinimumLifetimeMultiplier, Native::kMaximumLifetimeMultiplier, "%.1fx", ImGuiSliderFlags_AlwaysClamp))
			SetLifetimeMultiplier(std::round(multiplier * 10.0F) / 10.0F);
		Util::AddTooltip(T("feature.screen_space_physical_particles.native.lifetime_tooltip", "Scales lifetime, fading and animation for newly imported particles. Higher values increase particle counts."));
		if (!HooksInstalled())
			ImGui::TextWrapped(T("feature.screen_space_physical_particles.native.hook_unavailable", "Disabled: native system-update hook is unavailable."));
		const auto& diagnostics = Core::ParticleRuntime::GetSingleton().Diagnostics();
		if (diagnostics.valid && feature < Core::kMaxParticleFeatures)
			ImGui::Text(T("feature.screen_space_physical_particles.native.gpu_counts", "GPU live: %u | Allocated: %llu | Dropped: %llu"),
				diagnostics.liveByFeature[feature], diagnostics.grantedByFeature[feature], diagnostics.droppedByFeature[feature]);
		Util::AddTooltip(T("feature.screen_space_physical_particles.native.gpu_counts_tooltip", "Latest GPU counts. Allocated and dropped are cumulative."));
		const bool developerMode = SettingsUI::DeveloperMode();
		if (developerMode && ImGui::CollapsingHeader(T("feature.screen_space_physical_particles.native.diagnostics", "Native particle diagnostics"))) {
			ImGui::Text(T("feature.screen_space_physical_particles.native.hook", "Hook: %s"), HooksInstalled() ? T("feature.screen_space_physical_particles.native.hook_scheme", "system update, pending emission batches") : T("feature.screen_space_physical_particles.native.unavailable", "unavailable"));
			ImGui::Checkbox(T("feature.screen_space_physical_particles.native.white_quads", "Render imported particles as white quads"), &debugQuads);
			Util::AddTooltip(T("feature.screen_space_physical_particles.native.white_quads_tooltip", "Displays imported particles as solid white quads for this session."));
			bool logging = Verbose();
			if (ImGui::Checkbox(T("feature.screen_space_physical_particles.native.log_admission", "Log admission decisions"), &logging))
				verbose.store(logging, std::memory_order_relaxed);
			Util::AddTooltip(T("feature.screen_space_physical_particles.native.log_admission_tooltip", "Logs sampled admission decisions for this session."));
			ImGui::Text(T("feature.screen_space_physical_particles.native.transferred", "Transferred: %llu | Rejected batches: %llu"), imported.load(), rejected.load());
			ImGui::Text(T("feature.screen_space_physical_particles.native.fallback", "Native fallback: materials %llu | physics %llu | inbox %llu"),
				materialFull.load(), physicsFull.load(), inboxFull.load());
			ImGui::Text(T("feature.screen_space_physical_particles.native.contention", "Contended inbox batches: %llu"), inboxWaits.load());
			Util::AddTooltip(T("feature.screen_space_physical_particles.native.contention_tooltip", "Cumulative admission attempts. GPU Dropped counts capacity failures after transfer."));
		}
		ImGui::TextDisabled(T("feature.screen_space_physical_particles.native.supported", "Supported effects and limitations (?)"));
		Util::AddTooltip(T("feature.screen_space_physical_particles.native.supported_tooltip", "Supports billboard textures, atlas animation, palettes, soft fading and selected gravity modifiers. Lit, refractive, animated-material and mesh effects stay native."));
		if (developerMode && ImGui::CollapsingHeader(T("feature.screen_space_physical_particles.native.cache", "Material and physics cache"))) {
			std::unique_lock lock(inboxMutex, std::try_to_lock);
			if (!lock.owns_lock()) {
				ImGui::TextUnformatted(T("feature.screen_space_physical_particles.native.cache_busy", "Admission active; cache details available next frame."));
				return;
			}
			const auto materials = static_cast<unsigned>(std::ranges::count_if(slots, [](const Slot& slot) { return slot.occupied; }));
			const auto profiles = static_cast<unsigned>(std::ranges::count_if(physicsSlots, [](const PhysicsSlot& slot) { return slot.occupied; }));
			const unsigned queued = pendingCount, submitted = uploadCount;
			const auto recycledMaterialCount = recycledMaterials, recycledPhysicsCount = recycledPhysics;
			std::vector<std::string> names;
			for (unsigned i = 0; i < slots.size(); ++i)
				if (slots[i].occupied)
					names.push_back(std::format("{}: {} [{}]", i + 1, slots[i].textureName, slots[i].ready ? T("feature.screen_space_physical_particles.native.ready", "ready") : T("feature.screen_space_physical_particles.native.waiting", "waiting for renderer")));
			lock.unlock();
			ImGui::Text(T("feature.screen_space_physical_particles.native.cache_counts", "Materials: %u / %u | Physics: %u / %u"), materials, Native::kMaterialLimit, profiles, Native::kPhysicsLimit);
			ImGui::Text(T("feature.screen_space_physical_particles.native.queued", "Queued: %u | Submitted: %u"), queued, submitted);
			ImGui::Text(T("feature.screen_space_physical_particles.native.recycled", "Recycled materials/physics: %llu / %llu"), recycledMaterialCount, recycledPhysicsCount);
			for (const auto& name : names)
				ImGui::TextWrapped("%s", name.c_str());
		}
	}

}
