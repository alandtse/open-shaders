#include "GPUParticles.h"

#include <bit>
#include <imgui.h>

#include "Globals.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/DevBenchUx.h"
#include "Utils/Game.h"

#define I18N_KEY_PREFIX "feature.gpu_particles."

namespace
{
	constexpr float kMaxDeltaTime = 0.1f;
	constexpr uint32_t kGroupSize = 64;
	constexpr uint32_t kMaxChunks = GPUParticles::kPoolSlots / GPUParticlesRuntime::kChunkSlots;

	template <class T>
	eastl::unique_ptr<Buffer> MakeBuffer(uint32_t a_count, bool a_gpuWritten, const char* a_name)
	{
		auto buffer = eastl::make_unique<Buffer>(StructuredBufferDesc<T>(a_count, a_gpuWritten, !a_gpuWritten), nullptr, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{ .Format = DXGI_FORMAT_UNKNOWN, .ViewDimension = D3D11_SRV_DIMENSION_BUFFER };
		srvDesc.Buffer.NumElements = a_count;
		buffer->CreateSRV(srvDesc);
		if (a_gpuWritten) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{ .Format = DXGI_FORMAT_UNKNOWN, .ViewDimension = D3D11_UAV_DIMENSION_BUFFER };
			uavDesc.Buffer.NumElements = a_count;
			buffer->CreateUAV(uavDesc);
		}
		return buffer;
	}

	uint32_t Groups(size_t a_threads)
	{
		return static_cast<uint32_t>((a_threads + kGroupSize - 1) / kGroupSize);
	}
}

std::pair<std::string, std::vector<std::string>> GPUParticles::GetFeatureSummary()
{
	return { T(TKEY("description"), "Particle effects simulated on the GPU, from a shared pool every effect draws its particles from"), {} };
}

void GPUParticles::DrawSettings()
{
	ImGui::Text("%s %u / %u", T(TKEY("live_effects"), "Live effects:"), static_cast<uint32_t>(kernel.Live().size()), kMaxInstances);
}

void GPUParticles::Fail(const char* a_where, const std::exception& a_error)
{
	logger::error("[GPU Particles] {} failed ({}); the feature stays off until the game restarts", a_where, a_error.what());
	failed = true;
	drawChunks = 0;
	kernel.ResetAll();
	particles.reset();
	deadList.reset();
	deadCounts.reset();
	instances.reset();
	prefix.reset();
	chunks.reset();
	ranges.reset();
	rangeChunks.reset();
	looksBuffer.reset();
	dispatchCB.reset();
	for (auto& drawCB : drawCBs)
		drawCB = nullptr;
	worldCamera = nullptr;
	additiveBlend = nullptr;
	alphaBlend = nullptr;
	noCull = nullptr;
	noDepth = nullptr;
}

void GPUParticles::SetupResources()
{
	try {
		CreateResources();
	} catch (const std::exception& e) {
		Fail("Creating its GPU resources", e);
	}
}

void GPUParticles::CreateResources()
{
	particles = MakeBuffer<GPUParticlesRuntime::ParticleData>(kPoolSlots, true, "GPUParticles::Particles");
	deadList = MakeBuffer<uint32_t>(kPoolSlots, true, "GPUParticles::DeadList");
	deadCounts = MakeBuffer<uint32_t>(kMaxInstances, true, "GPUParticles::DeadCounts");
	instances = MakeBuffer<GPUParticlesRuntime::InstanceSimData>(kMaxInstances, false, "GPUParticles::Instances");
	prefix = MakeBuffer<GPUParticlesRuntime::EmitPrefixEntry>(kMaxInstances, false, "GPUParticles::EmitPrefix");
	chunks = MakeBuffer<GPUParticlesRuntime::ActiveSlabChunk>(kMaxChunks, false, "GPUParticles::Chunks");
	ranges = MakeBuffer<std::array<uint32_t, 4>>(kMaxInstances, false, "GPUParticles::ClearRanges");
	rangeChunks = MakeBuffer<std::array<uint32_t, 2>>(kMaxChunks, false, "GPUParticles::ClearChunks");
	dispatchCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<DispatchCB>(), "GPUParticles::DispatchCB");
	looksBuffer = MakeBuffer<InstanceLook>(kMaxInstances, false, "GPUParticles::Looks");
	auto device = globals::d3d::device;
	for (uint32_t pass = 0; pass < drawCBs.size(); ++pass) {
		const DispatchCB values{ pass & 1, pass >> 1, 0, 0 };
		const D3D11_BUFFER_DESC desc{ .ByteWidth = sizeof(values), .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_CONSTANT_BUFFER };
		const D3D11_SUBRESOURCE_DATA data{ .pSysMem = &values };
		DX::ThrowIfFailed(device->CreateBuffer(&desc, &data, drawCBs[pass].put()));
		Util::SetResourceName(drawCBs[pass].get(), "GPUParticles::DrawCB%u", pass);
	}
	D3D11_BLEND_DESC blendDesc{};
	auto& target = blendDesc.RenderTarget[0];
	target = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
	DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, additiveBlend.put()));
	Util::SetResourceName(additiveBlend.get(), "GPUParticles::AdditiveBlend");
	target.SrcBlend = D3D11_BLEND_SRC_ALPHA;
	target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
	DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, alphaBlend.put()));
	Util::SetResourceName(alphaBlend.get(), "GPUParticles::AlphaBlend");
	const D3D11_RASTERIZER_DESC rasterDesc{ .FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthClipEnable = TRUE };
	DX::ThrowIfFailed(device->CreateRasterizerState(&rasterDesc, noCull.put()));
	Util::SetResourceName(noCull.get(), "GPUParticles::NoCull");
	const D3D11_DEPTH_STENCIL_DESC depthDesc{ .DepthEnable = FALSE, .DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO, .DepthFunc = D3D11_COMPARISON_ALWAYS };
	DX::ThrowIfFailed(device->CreateDepthStencilState(&depthDesc, noDepth.put()));
	Util::SetResourceName(noDepth.get(), "GPUParticles::NoDepth");

	kernel.ConfigurePool(0, kSuperblocks, 0);
	LoadEmitters();
	CompileShaders();
}

void GPUParticles::LoadEmitters()
{
	std::vector<GPUParticlesRuntime::ArchetypeSummary> summaries;
	std::vector<GPUParticlesRuntime::EmitterParams> emitterParams;
	looks.clear();
	auto files = clib_util::distribution::get_configs(R"(Data\SKSE\Plugins\GPUParticles\Emitters)", "", ".ini");
	std::ranges::sort(files);
	for (const auto& path : files) {
		CSimpleIniA ini;
		ini.SetUnicode();
		if (ini.LoadFile(path.c_str()) < 0) {
			logger::warn("[GPU Particles] {} could not be read", path);
			continue;
		}
		auto parsed = GPUParticlesRuntime::ParseEmitter([&](const char* a_section, const char* a_key) { return ini.GetValue(a_section, a_key); });
		if (!parsed) {
			logger::warn("[GPU Particles] {} names no emitter, or one this build does not draw (billboards with a sphere, point, box, cone or cylinder shape)", path);
			continue;
		}
		if (std::ranges::any_of(summaries, [&](const auto& a_summary) { return a_summary.name == parsed->summary.name; })) {
			logger::warn("[GPU Particles] {} repeats the emitter name {}; the first file keeps it", path, parsed->summary.name);
			continue;
		}
		summaries.push_back(std::move(parsed->summary));
		emitterParams.push_back(parsed->params);
		looks.push_back(parsed->look);
	}
	logger::info("[GPU Particles] {} emitter(s) from {} file(s)", summaries.size(), files.size());
	SetPresets(std::move(summaries), std::move(emitterParams));
}

void GPUParticles::ClearShaderCache()
{
	clearCS.Reset();
	wipeCS.Reset();
	emitCS.Reset();
	simulateCS.Reset();
	drawVS.Reset();
	drawPS.Reset();
	CompileShaders();
}

bool GPUParticles::CompileShaders()
{
	const bool ok = clearCS.Get(L"Data\\Shaders\\GPUParticles\\ClearCS.hlsl", {}, "cs_5_0", "main", "GPUParticles::ClearCS") &&
	                wipeCS.Get(L"Data\\Shaders\\GPUParticles\\ClearCS.hlsl", { { "WIPE", "" } }, "cs_5_0", "main", "GPUParticles::WipeCS") &&
	                emitCS.Get(L"Data\\Shaders\\GPUParticles\\EmitCS.hlsl", {}, "cs_5_0", "main", "GPUParticles::EmitCS") &&
	                simulateCS.Get(L"Data\\Shaders\\GPUParticles\\SimulateCS.hlsl", {}, "cs_5_0", "main", "GPUParticles::SimulateCS") &&
	                drawVS.Get(L"Data\\Shaders\\GPUParticles\\BillboardDraw.hlsl", {}, "vs_5_0", "VSMain", "GPUParticles::BillboardVS") &&
	                drawPS.Get(L"Data\\Shaders\\GPUParticles\\BillboardDraw.hlsl", {}, "ps_5_0", "PSMain", "GPUParticles::BillboardPS");
	if (!ok)
		logger::error("[GPU Particles] a shader failed to compile; no particle is simulated or drawn until the shaders are rebuilt");
	return ok;
}

void GPUParticles::SetPresets(std::vector<GPUParticlesRuntime::ArchetypeSummary> a_summaries, std::vector<GPUParticlesRuntime::EmitterParams> a_params)
{
	params = std::move(a_params);
	kernel.ResetAll(std::make_shared<const GPUParticlesRuntime::ArchetypeRegistry>(std::move(a_summaries)));
}

void GPUParticles::OnSceneTransitionReset(bool)
{
	kernel.ResetAll();
	drawChunks = 0;
}

void GPUParticles::Upload(Buffer& a_buffer, const void* a_data, size_t a_bytes)
{
	auto context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	DX::ThrowIfFailed(context->Map(a_buffer.resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	std::memcpy(mapped.pData, a_data, std::min<size_t>(a_bytes, a_buffer.desc.ByteWidth));
	context->Unmap(a_buffer.resource.get(), 0);
}

void GPUParticles::Dispatch(ID3D11ComputeShader* a_shader, ID3D11ShaderResourceView* const (&a_srvs)[2], const DispatchCB& a_cb, uint32_t a_groups)
{
	auto context = globals::d3d::context;
	dispatchCB->Update(a_cb);
	ID3D11Buffer* cb = dispatchCB->CB();
	context->CSSetConstantBuffers(0, 1, &cb);
	context->CSSetShaderResources(0, 2, a_srvs);
	context->CSSetShader(a_shader, nullptr, 0);
	context->Dispatch(a_groups, 1, 1);
}

void GPUParticles::EarlyPrepass()
{
	const bool paused = globals::game::ui && globals::game::ui->GameIsPaused();
	const float dt = paused ? 0.0f : std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, kMaxDeltaTime);
	drawChunks = 0;
	drawsBlend = {};
	worldCameraCopied = false;
	if (failed || !clearCS || !wipeCS || !emitCS || !simulateCS)
		return;
	const uint32_t refusedBefore = kernel.RefusedSpawns();
	const bool wipe = kernel.ConsumeAndAdvance(dt, paused, clears);
	if (refusedBefore == 0 && kernel.RefusedSpawns() != 0)
		logger::warn("[GPU Particles] the particle pool is full; an effect was not started (logged once)");
	if (kernel.Live().empty() && clears.empty() && !wipe)
		return;
	GPUParticlesRuntime::BuildFramePlan(kernel, params, 0, dt, paused, kSpawnBudget, plan);

	auto context = globals::d3d::context;
	try {
		RunUpdate(dt, wipe);
		updateFailures = 0;
	} catch (const std::exception& e) {
		logger::warn("[GPU Particles] a frame's upload failed ({}); every effect was stopped and the pool is wiped next frame", e.what());
		kernel.ResetAll();
		drawChunks = 0;
		if (++updateFailures >= kMaxUpdateFailures)
			Fail("Uploading a frame", e);
	}

	ID3D11UnorderedAccessView* const noUavs[3] = {};
	ID3D11ShaderResourceView* const noSrvs[2] = {};
	ID3D11Buffer* const noCb = nullptr;
	context->CSSetUnorderedAccessViews(0, 3, noUavs, nullptr);
	context->CSSetShaderResources(0, 2, noSrvs);
	context->CSSetConstantBuffers(0, 1, &noCb);
	context->CSSetShader(nullptr, nullptr, 0);
	++frameIndex;
}

void GPUParticles::RunUpdate(float a_dt, bool a_wipe)
{
	CS_GPU_PASS("GPUParticles::Update");
	auto context = globals::d3d::context;
	ID3D11UnorderedAccessView* uavs[3] = { particles->uav.get(), deadList->uav.get(), deadCounts->uav.get() };
	context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);

	if (a_wipe) {
		ID3D11ShaderResourceView* const none[2] = {};
		Dispatch(wipeCS.get(), none, { kPoolSlots, kMaxInstances, 0, 0 }, Groups(std::max(kPoolSlots, kMaxInstances)));
	}
	for (size_t next = 0; next < clears.size();) {
		clearRanges.clear();
		clearChunks.clear();
		for (uint32_t row = 0; next < clears.size() && row < kMaxInstances; ++next, ++row) {
			const auto& clear = clears[next];
			if (row != 0 && clearChunks.size() / 2 + clear.quota / GPUParticlesRuntime::kChunkSlots > kMaxChunks)
				break;
			clearRanges.insert(clearRanges.end(), { clear.slotBase, clear.quota, clear.deadCountIndex, 0u });
			for (uint32_t base = 0; base < clear.quota; base += GPUParticlesRuntime::kChunkSlots)
				clearChunks.insert(clearChunks.end(), { clear.slotBase + base, row });
		}
		Upload(*ranges, clearRanges.data(), clearRanges.size() * sizeof(uint32_t));
		Upload(*rangeChunks, clearChunks.data(), clearChunks.size() * sizeof(uint32_t));
		const uint32_t chunkCount = static_cast<uint32_t>(clearChunks.size() / 2);
		ID3D11ShaderResourceView* const views[2] = { ranges->srv.get(), rangeChunks->srv.get() };
		Dispatch(clearCS.get(), views, { chunkCount, 0, 0, 0 }, chunkCount);
	}
	if (!plan.instances.empty()) {
		Upload(*instances, plan.instances.data(), plan.instances.size() * sizeof(GPUParticlesRuntime::InstanceSimData));
		if (plan.totalSpawns != 0) {
			Upload(*prefix, plan.prefix.data(), plan.prefix.size() * sizeof(GPUParticlesRuntime::EmitPrefixEntry));
			ID3D11ShaderResourceView* const views[2] = { instances->srv.get(), prefix->srv.get() };
			Dispatch(emitCS.get(), views, { plan.totalSpawns, static_cast<uint32_t>(plan.prefix.size()), frameIndex, 0 }, Groups(plan.totalSpawns));
		}
		rowLooks.resize(plan.instances.size());
		for (size_t row = 0; row < plan.instances.size(); ++row) {
			const uint32_t archetype = kernel.Record(plan.instances[row].slotParams[2]).archetypeIndex;
			auto& rowLook = rowLooks[row];
			rowLook = {};
			if (archetype < looks.size()) {
				const auto& look = looks[archetype];
				std::ranges::copy(look.size, rowLook.size);
				for (size_t key = 0; key < 4; ++key)
					std::ranges::copy(look.color[key], rowLook.color[key]);
				rowLook.softness = look.softness;
				rowLook.additive = look.additive ? 1u : 0u;
				drawsBlend[rowLook.additive] = true;
			}
		}
		Upload(*looksBuffer, rowLooks.data(), rowLooks.size() * sizeof(InstanceLook));
		if (!plan.chunks.empty()) {
			Upload(*chunks, plan.chunks.data(), plan.chunks.size() * sizeof(GPUParticlesRuntime::ActiveSlabChunk));
			drawChunks = static_cast<uint32_t>(plan.chunks.size());
		}
		if (a_dt > 0.0f && !plan.chunks.empty()) {
			ID3D11ShaderResourceView* const views[2] = { instances->srv.get(), chunks->srv.get() };
			const uint32_t chunkCount = static_cast<uint32_t>(plan.chunks.size());
			Dispatch(simulateCS.get(), views, { std::bit_cast<uint32_t>(a_dt), chunkCount, 0, 0 }, chunkCount);
		}
	}
}

void GPUParticles::Prepass()
{
	ID3D11Buffer* perFrame = *globals::game::perFrame;
	if (failed || drawChunks == 0 || !perFrame)
		return;
	if (!worldCamera) {
		D3D11_BUFFER_DESC desc{};
		perFrame->GetDesc(&desc);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.CPUAccessFlags = 0;
		try {
			DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, worldCamera.put()));
		} catch (const std::exception& e) {
			Fail("Creating its camera buffer", e);
			return;
		}
		Util::SetResourceName(worldCamera.get(), "GPUParticles::WorldCamera");
	}
	globals::d3d::context->CopyResource(worldCamera.get(), perFrame);
	worldCameraCopied = true;
}

void GPUParticles::RegisterUxActions()
{
	FEATURE_COMMAND("spawn",
		"Start one effect of an emitter preset. Args: preset (an [Emitter] Name), position [x, y, z] in world units (default: 150 units ahead of the player, 50 up), seconds (default, or 0 and below: until cleared).",
		[](Feature* a_self, const json& a_args) {
			auto* self = static_cast<GPUParticles*>(a_self);
			if (self->failed) {
				logger::warn("[GPU Particles] devbench spawn: the feature is off after a GPU failure (see the error above); restart the game");
				return;
			}
			GPUParticlesRuntime::SpawnRequest request;
			request.presetName = a_args.value("preset", std::string{});
			request.durationSeconds = a_args.value("seconds", -1.0f);
			if (const auto position = a_args.find("position"); position != a_args.end() && position->is_array() && position->size() == 3) {
				for (size_t axis = 0; axis < 3; ++axis)
					request.worldPos[axis] = position->at(axis).get<float>();
			} else if (const auto* player = globals::game::player) {
				const auto origin = player->GetPosition();
				const float heading = player->GetAngleZ();
				request.worldPos[0] = origin.x + 150.0f * std::sin(heading);
				request.worldPos[1] = origin.y + 150.0f * std::cos(heading);
				request.worldPos[2] = origin.z + 50.0f;
			}
			if (self->kernel.Spawn(std::move(request)) == GPUParticlesRuntime::kInvalidToken)
				logger::warn("[GPU Particles] devbench spawn: no preset of that name, or no free effect slot");
		});
	FEATURE_RENDER_COMMAND("clear", "Stop every running effect and empty the particle pool.", [](Feature* a_self, const json&) {
		static_cast<GPUParticles*>(a_self)->kernel.ResetAll();
	});
	FEATURE_RENDER_QUERY("status", "Return the loaded emitter presets, the live effects, the spawns the full pool refused and the pool size.", [](const Feature* a_self, const json&) -> json {
		const auto* self = static_cast<const GPUParticles*>(a_self);
		json presets = json::array();
		const auto registry = self->kernel.Archetypes();
		for (size_t index = 0; index < registry->Size(); ++index)
			presets.push_back(registry->At(index).name);
		return json({ { "presets", presets }, { "liveEffects", self->kernel.Live().size() }, { "refusedSpawns", self->kernel.RefusedSpawns() }, { "poolSlots", kPoolSlots }, { "spawnBudget", kSpawnBudget } });
	});
}

void GPUParticles::OnWorldRenderEnd(RE::RENDER_TARGET a_renderTarget)
{
	if (failed || a_renderTarget != RE::RENDER_TARGET::kMAIN || drawChunks == 0 || !drawVS || !drawPS || !worldCameraCopied)
		return;
	CS_GPU_PASS("GPUParticles::Draw");
	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	auto* rtv = Util::AsReal(main.RTV);
	auto* depthSRV = Util::AsReal(depth.depthSRV);
	if (!rtv || !depthSRV)
		return;

	Util::FullscreenPassScope savedState(context);
	winrt::com_ptr<ID3D11ShaderResourceView> savedVSViews[4];
	for (UINT slot = 0; slot < 4; ++slot)
		context->VSGetShaderResources(slot, 1, savedVSViews[slot].put());

	const auto renderSize = Util::ConvertToDynamic(globals::state->screenSize, true);
	const uint32_t eyes = globals::game::isVR ? 2u : 1u;
	ID3D11Buffer* camera = worldCamera.get();
	ID3D11ShaderResourceView* vsViews[4] = { particles->srv.get(), instances->srv.get(), chunks->srv.get(), looksBuffer->srv.get() };
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	context->IASetInputLayout(nullptr);
	context->VSSetShader(drawVS.get(), nullptr, 0);
	context->GSSetShader(nullptr, nullptr, 0);
	context->HSSetShader(nullptr, nullptr, 0);
	context->DSSetShader(nullptr, nullptr, 0);
	context->PSSetShader(drawPS.get(), nullptr, 0);
	context->VSSetConstantBuffers(12, 1, &camera);
	context->PSSetConstantBuffers(12, 1, &camera);
	context->VSSetShaderResources(0, 4, vsViews);
	context->OMSetRenderTargets(1, &rtv, nullptr);
	context->PSSetShaderResources(4, 1, &depthSRV);
	context->RSSetState(noCull.get());
	context->OMSetDepthStencilState(noDepth.get(), 0);
	for (uint32_t eye = 0; eye < eyes; ++eye) {
		const float width = renderSize.x / eyes;
		const D3D11_VIEWPORT viewport{ width * eye, 0.0f, width, renderSize.y, 0.0f, 1.0f };
		context->RSSetViewports(1, &viewport);
		for (uint32_t additive = 0; additive < 2; ++additive) {
			if (!drawsBlend[additive])
				continue;
			ID3D11Buffer* drawBuffer = drawCBs[eye * 2 + additive].get();
			context->VSSetConstantBuffers(0, 1, &drawBuffer);
			context->PSSetConstantBuffers(0, 1, &drawBuffer);
			context->OMSetBlendState(additive ? additiveBlend.get() : alphaBlend.get(), nullptr, 0xffffffff);
			context->DrawInstanced(4, drawChunks * GPUParticlesRuntime::kChunkSlots, 0, 0);
		}
	}

	for (UINT slot = 0; slot < 4; ++slot) {
		ID3D11ShaderResourceView* view = savedVSViews[slot].get();
		context->VSSetShaderResources(slot, 1, &view);
	}
}

#undef I18N_KEY_PREFIX
