#include "WindField.h"
#include "PressureFilter.h"

#include "Buffer.h"
#include "Features/Wind/Wind.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/MathUtils.h"

#include <algorithm>
#include <cmath>

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		constexpr std::uint32_t kMaximumSubsteps = 64;
		constexpr float kMaximumSourceVector = 1000000.0F;

		bool ValidSource(float3 a_position, float3 a_force, float a_radius)
		{
			return Util::IsFinite(a_position) && Util::IsFinite(a_force) &&
			       a_force.LengthSquared() <= kMaximumSourceVector * kMaximumSourceVector &&
			       std::isfinite(a_radius) && a_radius > 0.0F && a_radius <= 65536.0F;
		}
	}

	WindField::~WindField() = default;

	WindField& WindField::GetSingleton() noexcept
	{
		static WindField instance;
		return instance;
	}

	void WindField::SetupResources()
	{
		if (samplingCB)
			return;
		auto* device = globals::d3d::device;
		if (!device || !globals::d3d::context)
			return;
		D3D11_SAMPLER_DESC sampleDesc{};
		sampleDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sampleDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampleDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampleDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampleDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&sampleDesc, sampler.put()));
		Util::SetResourceName(sampler.get(), "SSPP::WindSampler");
		solverCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SolverConstants>(), "SSPP Force Solver");
		pressureFilterCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PressureFilter>(), "SSPP Pressure Filter");
		disabledCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SamplingConstants>(), "SSPP Disabled Force");
		disabledCB->Update(SamplingConstants{});
		sourceBuffer = std::make_unique<StructuredBuffer>(
			StructuredBufferDesc<Source>(kMaximumSources, false, true),
			kMaximumSources, "SSPP Force Sources");
		sourceBuffer->CreateSRV();
		samplingCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SamplingConstants>(), "SSPP Force Mapping");
		PublishMapping();
	}

	bool WindField::AddForce(float3 a_position, float3 a_velocityImpulse, float a_radius)
	{
		return QueueImpulse({ a_position, a_radius, a_velocityImpulse, 1.0F });
	}

	bool WindField::AddRadialForce(float3 a_position, float a_speed, float a_radius)
	{
		return QueueImpulse({ a_position, a_radius, { a_speed, 0.0F, 0.0F }, 2.0F });
	}

	bool WindField::QueueImpulse(const Source& a_source)
	{
		if (!ValidSource(a_source.position, a_source.force, a_source.radius))
			return false;
		std::unique_lock lock(sourceMutex, std::try_to_lock);
		if (!lock.owns_lock()) {
			rejectedImpulses.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		for (std::uint32_t index = 0; index < pendingCount; ++index) {
			auto& pending = pendingImpulses[index];
			const float mergeRadius = (a_source.impulse > 1.5F ? 0.01F : 0.25F) * std::min(a_source.radius, pending.radius);
			if (pending.impulse == a_source.impulse &&
				std::abs(pending.radius - a_source.radius) <= 0.1F * a_source.radius &&
				(pending.position - a_source.position).LengthSquared() <= mergeRadius * mergeRadius) {
				pending.force += a_source.force;
				const float magnitude = pending.force.Length();
				if (magnitude > kMaximumSourceVector)
					pending.force *= kMaximumSourceVector / magnitude;
				mergedImpulses.fetch_add(1, std::memory_order_relaxed);
				return true;
			}
		}
		if (pendingCount == kMaximumImpulses) {
			rejectedImpulses.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		pendingImpulses[pendingCount++] = a_source;
		return true;
	}

	WindField::EmitterHandle WindField::AddForceEmitter(const Emitter& a_emitter)
	{
		if (!ValidSource(a_emitter.position, a_emitter.acceleration, a_emitter.radius))
			return {};
		std::scoped_lock lock(sourceMutex);
		for (std::uint32_t index = 0; index < kMaximumEmitters; ++index) {
			auto& slot = emitters[index];
			if (!slot.active) {
				slot.emitter = a_emitter;
				slot.active = true;
				return { index, slot.generation };
			}
		}
		return {};
	}

	bool WindField::UpdateForceEmitter(EmitterHandle a_handle, const Emitter& a_emitter)
	{
		if (!a_handle.Valid() || !ValidSource(a_emitter.position, a_emitter.acceleration, a_emitter.radius))
			return false;
		std::scoped_lock lock(sourceMutex);
		auto& slot = emitters[a_handle.index];
		if (!slot.active || slot.generation != a_handle.generation)
			return false;
		slot.emitter = a_emitter;
		return true;
	}

	bool WindField::RemoveForceEmitter(EmitterHandle a_handle)
	{
		if (!a_handle.Valid())
			return false;
		std::scoped_lock lock(sourceMutex);
		auto& slot = emitters[a_handle.index];
		if (!slot.active || slot.generation != a_handle.generation)
			return false;
		slot.active = false;
		++slot.generation;
		return true;
	}

	void WindField::Reset()
	{
		{
			std::scoped_lock lock(sourceMutex);
			pendingCount = 0;
			for (auto& slot : emitters) {
				slot.active = false;
				++slot.generation;
			}
		}
		ready = false;
		elapsed = 0.0F;
		windTime = 0.0;
		travelingGusts.Reset();
		lastSourceCount = 0;
		lastSubsteps = 0;
		rejectedImpulses.store(0, std::memory_order_relaxed);
		mergedImpulses.store(0, std::memory_order_relaxed);
		if (samplingCB) {
			const float clear[4]{};
			for (auto& cascade : volumes)
				for (auto& volume : cascade)
					if (volume.uav)
						globals::d3d::context->ClearUnorderedAccessViewFloat(volume.uav.get(), clear);
			PublishMapping();
		}
	}

	void WindField::ClearShaderCache()
	{
		solver = nullptr;
		injectionShader = nullptr;
		localProjectionShader = nullptr;
	}

	void WindField::SetAmbientWind(float3 a_velocity) noexcept
	{
		ambientVelocity = ValidSource({}, a_velocity, 1.0F) ? a_velocity : float3{};
	}

	void WindField::SetCoreWindScales(float a_ambientScale, float a_transientScale) noexcept
	{
		coreAmbientScale = std::isfinite(a_ambientScale) ? std::max(a_ambientScale, 0.0F) : 0.0F;
		coreTransientScale = std::isfinite(a_transientScale) ? std::max(a_transientScale, 0.0F) : 0.0F;
	}

	bool WindField::UsesCoreWind() noexcept
	{
		return globals::features::wind.loaded;
	}

	void WindField::PublishMapping()
	{
		SamplingConstants constants{};
		constants.enabled = Ready() ? 1U : 0U;
		constants.airDensity = std::clamp(settings.airDensity, 0.1F, 5.0F);
		for (std::uint32_t index = 0; index < kCascadeCount; ++index) {
			const auto& captured = cascades[index];
			constants.originsCellSizes[index] = float4{ captured.origin.x, captured.origin.y, captured.origin.z, captured.cellSize };
		}
		samplingCB->Update(constants);
		constants.enabled = 0;
		disabledCB->Update(constants);
		publishedAirDensity = settings.airDensity;
	}

	void WindField::BindSimulation(ID3D11DeviceContext* a_context) const
	{
		ID3D11ShaderResourceView* views[kCascadeCount]{};
		if (Ready())
			for (std::uint32_t index = 0; index < kCascadeCount; ++index)
				views[index] = SRV(index);
		ID3D11Buffer* constants = Ready() && samplingCB ? samplingCB->CB() :
		                                                  (disabledCB ? disabledCB->CB() : nullptr);
		auto* linearSampler = sampler.get();
		a_context->CSSetShaderResources(25, kCascadeCount, views);
		a_context->CSSetConstantBuffers(6, 1, &constants);
		a_context->CSSetSamplers(5, 1, &linearSampler);
	}

	void WindField::DispatchCascade(std::uint32_t a_index) const
	{
		auto* context = globals::d3d::context;
		const auto width = (allocatedDimensions[a_index] + 3) / 4;
		context->Dispatch(width, width, (allocatedHeights[a_index] + 3) / 4);
	}

	void WindField::ProjectVelocity(std::uint32_t a_input, const VoxelClipmap& a_voxels, SolverConstants& a_constants)
	{
		auto* context = globals::d3d::context;
		const auto iterations = std::clamp(settings.pressureIterations, 20U, 100U);
		if (pressureFilterIterations != iterations) {
			pressureFilterCB->Update(PressureFilter::Build(iterations));
			pressureFilterIterations = iterations;
		}
		a_constants.cascade = 0;
		solverCB->Update(a_constants);
		auto* filter = pressureFilterCB->CB();
		context->CSSetConstantBuffers(1, 1, &filter);
		ID3D11ShaderResourceView* views[2 * kCascadeCount]{};
		ID3D11UnorderedAccessView* outputs[2 * kCascadeCount]{};
		for (std::uint32_t index = 0; index < kCascadeCount; ++index) {
			views[index] = volumes[index][a_input].srv.get();
			views[index + kCascadeCount] = a_voxels.SRV(index);
			outputs[index] = pressures[index].uav.get();
			outputs[index + kCascadeCount] = volumes[index][current].uav.get();
		}
		context->CSSetShaderResources(0, 2 * kCascadeCount, views);
		context->CSSetUnorderedAccessViews(0, 2 * kCascadeCount, outputs, nullptr);
		context->CSSetShader(localProjectionShader.get(), nullptr, 0);
		context->Dispatch(kCascadeCount, 1, 1);
		std::fill_n(views, 2 * kCascadeCount, nullptr);
		std::fill_n(outputs, 2 * kCascadeCount, nullptr);
		context->CSSetUnorderedAccessViews(0, 2 * kCascadeCount, outputs, nullptr);
		context->CSSetShaderResources(0, 2 * kCascadeCount, views);
		filter = nullptr;
		context->CSSetConstantBuffers(1, 1, &filter);
	}

	float WindField::SolverStepSeconds(const VoxelClipmap& a_voxels) const noexcept
	{
		const float smallestCell = std::max(a_voxels.Cascade(0).cellSize, 1.0F);
		const float viscosity = std::clamp(settings.kinematicViscosity, 0.0F, 1.0F) * kUnitsPerMeter * kUnitsPerMeter;
		return std::min(1.0F / std::clamp(settings.solverFrequency, 15U, 60U),
			smallestCell * smallestCell / std::max(6.0F * viscosity, Util::kDivisionEpsilon));
	}

	void WindField::AllocateVolumes(const VoxelClipmap& a_voxels)
	{
		for (std::uint32_t index = 0; index < kCascadeCount; ++index) {
			const auto dimension = a_voxels.Cascade(index).dimension;
			const auto height = a_voxels.Cascade(index).height;
			if (allocatedDimensions[index] == dimension && allocatedHeights[index] == height)
				continue;
			D3D11_TEXTURE3D_DESC desc{};
			desc.Width = desc.Height = dimension;
			desc.Depth = height;
			desc.MipLevels = 1;
			desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			const auto allocateVolume = [&](Volume& volume, const char* name, unsigned slot) {
				volume = {};
				DX::ThrowIfFailed(globals::d3d::device->CreateTexture3D(&desc, nullptr, volume.texture.put()));
				DX::ThrowIfFailed(globals::d3d::device->CreateShaderResourceView(volume.texture.get(), nullptr, volume.srv.put()));
				DX::ThrowIfFailed(globals::d3d::device->CreateUnorderedAccessView(volume.texture.get(), nullptr, volume.uav.put()));
				Util::SetResourceName(volume.texture.get(), "SSPP::Wind%s[%u][%u]", name, index, slot);
				Util::SetResourceName(volume.srv.get(), "SSPP::Wind%s[%u][%u] SRV", name, index, slot);
				Util::SetResourceName(volume.uav.get(), "SSPP::Wind%s[%u][%u] UAV", name, index, slot);
			};
			const float clear[4]{};
			for (unsigned slot = 0; slot < volumes[index].size(); ++slot) {
				auto& volume = volumes[index][slot];
				allocateVolume(volume, "Velocity", slot);
				globals::d3d::context->ClearUnorderedAccessViewFloat(volume.uav.get(), clear);
			}
			desc.Format = DXGI_FORMAT_R32_FLOAT;
			allocateVolume(pressures[index], "Pressure", 0);
			allocatedDimensions[index] = dimension;
			allocatedHeights[index] = height;
			ready = false;
		}
	}

	bool WindField::EnsureShaders()
	{
		const auto compileUpdate = [](winrt::com_ptr<ID3D11ComputeShader>& shader, const char* entry) {
			std::vector<std::pair<const char*, const char*>> defines;
			if (UsesCoreWind())
				defines.emplace_back("SSPP_CORE_WIND", "");
			if (!shader)
				shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
					L"Data/Shaders/ScreenSpacePhysicalParticles/Fields/WindFieldUpdateCS.hlsl", defines, "cs_5_0", entry)));
			return bool(shader);
		};
		if (!localProjectionShader)
			localProjectionShader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
				L"Data/Shaders/ScreenSpacePhysicalParticles/Fields/WindFieldLocalPressureCS.hlsl", {}, "cs_5_0", "PolynomialMain")));
		return localProjectionShader && compileUpdate(solver, "Main") && compileUpdate(injectionShader, "InjectMain");
	}

	bool WindField::GatherSources(std::array<Source, kMaximumSources>& a_sources,
		std::uint32_t& a_sourceCount, std::uint32_t& a_impulseCount)
	{
		std::unique_lock lock(sourceMutex, std::try_to_lock);
		if (!lock.owns_lock())
			return false;
		std::copy_n(pendingImpulses.begin(), pendingCount, a_sources.begin());
		a_sourceCount = pendingCount;
		a_impulseCount = pendingCount;
		pendingCount = 0;
		for (const auto& slot : emitters) {
			if (slot.active)
				a_sources[a_sourceCount++] = { slot.emitter.position, slot.emitter.radius, slot.emitter.acceleration, 0.0F };
		}
		return true;
	}

	WindField::SolverConstants WindField::BuildSolverConstants(float a_delta, std::uint32_t a_sourceCount,
		const VoxelClipmap& a_voxels) const noexcept
	{
		SolverConstants constants{};
		constants.sourceCount = a_sourceCount;
		constants.deltaTime = a_delta;
		constants.damping = settings.velocityHalfLife > 0.0F ? std::exp2(-a_delta / settings.velocityHalfLife) : 1.0F;
		constants.maximumSpeed = std::clamp(settings.maximumSpeed, 1.0F, 14000.0F);
		constants.ambientVelocity = float4{ ambientVelocity.x, ambientVelocity.y, ambientVelocity.z, 0.0F };
		constants.ambientGusts = float4{ std::clamp(settings.ambientGustStrength, 0.0F, 1.0F),
			1.0F / std::clamp(settings.ambientGustScale, 700.0F, 14000.0F), coreAmbientScale, coreTransientScale };
		for (std::uint32_t index = 0; index < kCascadeCount; ++index) {
			const auto& previous = cascades[index];
			constants.previousOrigins[index] = float4{ previous.origin.x, previous.origin.y, previous.origin.z, previous.cellSize };
			const auto& destination = a_voxels.Cascade(index);
			constants.currentOrigins[index] = float4{ destination.origin.x, destination.origin.y, destination.origin.z, destination.cellSize };
		}
		return constants;
	}

	void WindField::SolveSubsteps(std::uint32_t a_steps, float a_delta, std::array<Source, kMaximumSources>& a_sources,
		std::uint32_t a_sourceCount, bool a_coreWind, const VoxelClipmap& a_voxels, SolverConstants& a_constants)
	{
		auto* context = globals::d3d::context;
		ID3D11ShaderResourceView* nullViews[11]{};
		ID3D11UnorderedAccessView* nullUAV{};
		const float viscosity = std::clamp(settings.kinematicViscosity, 0.0F, 1.0F) * kUnitsPerMeter * kUnitsPerMeter;
		for (std::uint32_t step = 0; step < a_steps; ++step) {
			const auto& capture = a_voxels.Cascade(1);
			const std::array halfExtent{ capture.dimension * capture.cellSize * 0.5F,
				capture.dimension * capture.cellSize * 0.5F, capture.height * capture.cellSize * 0.5F };
			const std::array center{ capture.origin.x + capture.dimension * capture.cellSize * 0.5F,
				capture.origin.y + capture.dimension * capture.cellSize * 0.5F,
				capture.origin.z + capture.height * capture.cellSize * 0.5F };
			a_constants.sourceCount = a_sourceCount;
			if (!a_coreWind) {
				for (const auto& gust : travelingGusts.Update(a_delta, center, halfExtent,
						 { ambientVelocity.x, ambientVelocity.y, ambientVelocity.z }, settings.travelingGusts, settings.velocityHalfLife)) {
					a_sources[a_constants.sourceCount++] = { { gust.position[0], gust.position[1], gust.position[2] }, gust.radius,
						{ gust.acceleration[0], gust.acceleration[1], gust.acceleration[2] }, 0.0F };
				}
			}
			sourceBuffer->Update(a_sources.data(), sizeof(a_sources));
			lastSourceCount = a_constants.sourceCount;
			windTime = std::fmod(windTime + a_delta, 4096.0);
			a_constants.ambientVelocity.w = static_cast<float>(windTime / 4096.0);
			context->CSSetShader(solver.get(), nullptr, 0);
			const auto destination = 1U - current;
			a_constants.previousValid = (ready || step > 0) ? 1U : 0U;
			std::array<ID3D11ShaderResourceView*, 2 * kCascadeCount + 1> views{};
			for (std::uint32_t index = 0; index < kCascadeCount; ++index) {
				views[index] = SRV(index);
				views[index + kCascadeCount] = a_voxels.SRV(index);
			}
			views.back() = sourceBuffer->SRV();
			context->CSSetShaderResources(0, static_cast<UINT>(views.size()), views.data());
			for (std::uint32_t index = 0; index < kCascadeCount; ++index) {
				a_constants.cascade = index;
				const auto spacing = a_voxels.Cascade(index).cellSize;
				a_constants.diffusion = viscosity * a_delta / (spacing * spacing);
				solverCB->Update(a_constants);
				auto* output = volumes[index][destination].uav.get();
				context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				context->CSSetShader(solver.get(), nullptr, 0);
				DispatchCascade(index);
				context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
			}
			context->CSSetShaderResources(0, 11, nullViews);
			ProjectVelocity(destination, a_voxels, a_constants);
			a_constants.previousOrigins = a_constants.currentOrigins;
		}
	}

	void WindField::InjectImpulses(std::uint32_t a_impulseCount, SolverConstants& a_constants,
		const VoxelClipmap& a_voxels)
	{
		if (a_impulseCount == 0)
			return;
		auto* context = globals::d3d::context;
		ID3D11ShaderResourceView* nullViews[11]{};
		ID3D11UnorderedAccessView* nullUAV{};
		a_constants.sourceCount = a_impulseCount;
		a_constants.impulseScale = 1.0F;
		context->CSSetShader(injectionShader.get(), nullptr, 0);
		std::array<ID3D11ShaderResourceView*, 2 * kCascadeCount + 1> views{};
		for (std::uint32_t index = 0; index < kCascadeCount; ++index) {
			views[index] = SRV(index);
			views[index + kCascadeCount] = a_voxels.SRV(index);
		}
		views.back() = sourceBuffer->SRV();
		context->CSSetShaderResources(0, static_cast<UINT>(views.size()), views.data());
		for (std::uint32_t index = 0; index < kCascadeCount; ++index) {
			a_constants.cascade = index;
			solverCB->Update(a_constants);
			auto* output = volumes[index][1U - current].uav.get();
			context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			DispatchCascade(index);
			context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		}
		context->CSSetShaderResources(0, 11, nullViews);
		current = 1U - current;
	}

	void WindField::Update(float a_deltaTime, std::uint32_t a_frame, const VoxelClipmap& a_voxels)
	{
		SetupResources();
		if (samplingCB && publishedAirDensity != settings.airDensity)
			PublishMapping();
		if (!settings.enabled) {
			if (enabledLastFrame)
				Reset();
			enabledLastFrame = false;
			return;
		}
		enabledLastFrame = true;
		if (!(a_deltaTime > 0.0F) || !std::isfinite(a_deltaTime))
			return;
		elapsed += a_deltaTime;
		if (!a_voxels.Ready() || (ready && a_frame - lastUpdateFrame < std::clamp(settings.refreshFrames, 1U, 30U)))
			return;
		if (!samplingCB)
			return;
		const float delta = SolverStepSeconds(a_voxels);
		elapsed = std::min(elapsed, float(kMaximumSubsteps) * delta);
		const auto steps = static_cast<std::uint32_t>(std::min(float(kMaximumSubsteps), std::floor((elapsed + Util::kStepRoundingEpsilon) / delta)));
		if (steps == 0)
			return;
		AllocateVolumes(a_voxels);
		if (!EnsureShaders())
			return;

		std::array<Source, kMaximumSources> sources{};
		std::uint32_t sourceCount{};
		std::uint32_t impulseCount{};
		if (!GatherSources(sources, sourceCount, impulseCount))
			return;
		auto constants = BuildSolverConstants(delta, sourceCount, a_voxels);
		auto* context = globals::d3d::context;
		ID3D11ShaderResourceView* nullViews[11]{};
		context->CSSetShaderResources(25, kCascadeCount, nullViews);
		context->CSSetShader(solver.get(), nullptr, 0);
		auto* samplerState = sampler.get();
		context->CSSetSamplers(0, 1, &samplerState);
		auto* constantBuffer = solverCB->CB();
		context->CSSetConstantBuffers(0, 1, &constantBuffer);
		winrt::com_ptr<ID3D11Buffer> callerSharedSlot;
		const bool coreWind = UsesCoreWind();
		const bool bindCoreWind = coreWind && globals::state;
		if (bindCoreWind) {
			context->CSGetConstantBuffers(kSharedDataSlot, 1, callerSharedSlot.put());
			globals::state->BindSharedDataCS(context, false);
		}
		SolveSubsteps(steps, delta, sources, sourceCount, coreWind, a_voxels, constants);
		InjectImpulses(impulseCount, constants, a_voxels);
		context->CSSetShaderResources(9, 2, nullViews);
		context->CSSetShader(nullptr, nullptr, 0);
		if (bindCoreWind) {
			auto* restored = callerSharedSlot.get();
			context->CSSetConstantBuffers(kSharedDataSlot, 1, &restored);
		}
		for (std::uint32_t index = 0; index < kCascadeCount; ++index)
			cascades[index] = a_voxels.Cascade(index);
		ready = true;
		lastSubsteps = steps;
		lastUpdateFrame = a_frame;
		++revision;
		elapsed = std::max(0.0F, elapsed - steps * delta);
		PublishMapping();
	}
}
