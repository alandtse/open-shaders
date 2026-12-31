#include "IlluminationMotion.h"

#include "../GrassCollision.h"
#include "../GrassOptimizations.h"
#include "../TreeWind.h"
#include "../Wind/Wind.h"
#include "../Wind/WindStorm.h"
#include "Buffer.h"
#include "DX12NativeAcceleration.h"
#include "GpuPass.h"
#include "GraphicsInterop.h"
#include "IlluminationMotionData.h"
#include "NativeResourceUpload.h"
#include "State.h"
#include "Utils/ContentHash.h"
#include "Utils/GrassWindInput.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <directx/d3dx12.h>
#include <stdexcept>

namespace DX12Native
{
	namespace
	{
		using Instance = VegetationInstances::Instance;
		using PlacementRecord = VegetationInstances::Record;
		constexpr UINT kRow = VegetationInstances::kRow;
		constexpr UINT kPitch = kRow * sizeof(Instance);
		static_assert(kPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0);
		constexpr auto kShader = L"Data\\Shaders\\DX12NativeScene\\DeformIllumination.hlsl";

		struct Parameters
		{
			UINT first, count, trunk, storm;
			float time, stormTime, intensity, wrap;
		};

		winrt::com_ptr<ID3D11ShaderResourceView> RestPose(ID3D11Device* device, std::span<const PlacementRecord> records, const char* name)
		{
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			if (records.empty())
				return view;
			auto desc = StructuredBufferDesc<PlacementRecord>(UINT(records.size()), false);
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.CPUAccessFlags = 0;
			const D3D11_SUBRESOURCE_DATA data{ records.data() };
			winrt::com_ptr<ID3D11Buffer> buffer;
			DX::ThrowIfFailed(device->CreateBuffer(&desc, &data, buffer.put()));
			Util::SetResourceName(buffer.get(), "%s", name);
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srv.Buffer.NumElements = UINT(records.size());
			DX::ThrowIfFailed(device->CreateShaderResourceView(buffer.get(), &srv, view.put()));
			Util::SetResourceName(view.get(), "%s SRV", name);
			return view;
		}
	}

	struct IlluminationMotion::Resources
	{
		std::shared_ptr<WrappedResource> deformed;
		Util::ContentHash::Hash128 grassKey{}, treeKey{}, fixedKey{};
		bool treesAnimated = false;
		std::unique_ptr<ConstantBuffer> constants;
		winrt::com_ptr<ID3D11ShaderResourceView> grass, trees;
		winrt::com_ptr<ID3D12Resource> fixed, instances, acceleration, scratch;
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};

		Resources(const GraphicsBackend& backend, const VegetationInstances& scene, const Resources* previous)
		{
			auto* raster = backend.d3d11Device.get();
			auto device = backend.d3d12Device.as<ID3D12Device5>();
			auto& inputs = build.Inputs;
			inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
			inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
			               D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
			inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			inputs.NumDescs = scene.MovingCount() + UINT(scene.fixed.size());
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
			device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
			const auto resultSize = info.ResultDataMaxSizeInBytes;
			const auto scratchSize = std::max(info.ScratchDataSizeInBytes, info.UpdateScratchDataSizeInBytes);
			const uint64_t movingBytes = uint64_t(scene.Rows()) * kPitch;
			const uint64_t fixedBytes = scene.fixed.size() * sizeof(Instance);
			const auto hash = [](const auto& values) {
				return values.empty() ? Util::ContentHash::Hash128{} :
				                        Util::ContentHash::HashBytes(values.data(), values.size() * sizeof(values.front()));
			};
			grassKey = hash(scene.grass);
			treeKey = hash(scene.trees);
			fixedKey = hash(scene.fixed);
			const bool reuseTexture = previous && previous->layout.Footprint.Height == scene.Rows();
			const bool reuseGrass = previous && previous->grassKey == grassKey;
			const bool reuseTrees = previous && previous->treeKey == treeKey;
			const bool reuseFixed = previous && previous->fixedKey == fixedKey;
			const bool reuseInstances = previous && previous->instances->GetDesc().Width >= movingBytes + fixedBytes;
			const bool reuseTLAS = previous && previous->acceleration->GetDesc().Width >= resultSize && previous->scratch->GetDesc().Width >= scratchSize;
			const uint64_t bytes = (reuseTLAS ? 0 : resultSize + scratchSize) +
			                       (reuseInstances ? 0 : movingBytes + fixedBytes) + (reuseTexture ? 0 : movingBytes) +
			                       (reuseFixed ? 0 : fixedBytes) + (reuseGrass ? 0 : scene.grass.size() * sizeof(PlacementRecord)) +
			                       (reuseTrees ? 0 : scene.trees.size() * sizeof(PlacementRecord));
			TracyPlot("DX12.Illumination.MotionAllocationBytes", int64_t(bytes));
			TracyPlot("DX12.Illumination.MotionTLASReuse", int64_t(reuseTLAS));
			if (!resultSize || !scratchSize || scene.Rows() > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
				bytes > VideoMemoryBudget::Query(device.get(), 0).effectiveBytes)
				throw std::runtime_error("insufficient memory for vegetation refit");

			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = kPitch / sizeof(float4);
			desc.Height = scene.Rows();
			desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			deformed = reuseTexture ? previous->deformed : std::make_shared<WrappedResource>(desc, raster, device.get(), "RaytracedIllumination::DeformedInstances");
			layout.Footprint = { desc.Format, desc.Width, desc.Height, 1, kPitch };
			grass = reuseGrass ? previous->grass : RestPose(raster, scene.grass, "RaytracedIllumination::Grass");
			trees = reuseTrees ? previous->trees : RestPose(raster, scene.trees, "RaytracedIllumination::Trees");
			constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Parameters>(), "RaytracedIllumination::Motion");
			if (reuseFixed) {
				fixed = previous->fixed;
			} else if (fixedBytes) {
				fixed = Util::CreateNativeResource(device.get(), D3D12_HEAP_TYPE_UPLOAD, CD3DX12_RESOURCE_DESC::Buffer(fixedBytes),
					D3D12_RESOURCE_STATE_GENERIC_READ, L"RaytracedIllumination::StaticPlacements");
				Util::WriteNativeUpload(fixed.get(), scene.fixed.data(), fixedBytes);
			}
			instances = reuseInstances ? previous->instances : Util::CreateNativeResource(device.get(), D3D12_HEAP_TYPE_DEFAULT, CD3DX12_RESOURCE_DESC::Buffer(movingBytes + fixedBytes),
				D3D12_RESOURCE_STATE_COMMON, L"RaytracedIllumination::SecondaryInstances");
			constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			acceleration = reuseTLAS ? previous->acceleration : Util::CreateNativeResource(device.get(), D3D12_HEAP_TYPE_DEFAULT, CD3DX12_RESOURCE_DESC::Buffer(resultSize, uav),
				D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"RaytracedIllumination::SecondaryTLAS");
			scratch = reuseTLAS ? previous->scratch : Util::CreateNativeResource(device.get(), D3D12_HEAP_TYPE_DEFAULT, CD3DX12_RESOURCE_DESC::Buffer(scratchSize, uav),
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RaytracedIllumination::SecondaryScratch");
			inputs.InstanceDescs = instances->GetGPUVirtualAddress() + scene.First() * sizeof(Instance);
			build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
			build.DestAccelerationStructureData = acceleration->GetGPUVirtualAddress();
		}

		void Sample(const VegetationInstances& scene, ID3D11ComputeShader* grassCS, ID3D11ComputeShader* treeCS, bool trunk, bool billboard)
		{
			CS_GPU_PASS("RaytracedIllumination::Vegetation");
			auto* context = globals::d3d::context;
			constexpr UINT kFieldStart = 100;
			ID3D11ShaderResourceView* fields[22]{};
			ID3D11SamplerState* samplers[2]{};
			ID3D11Buffer* wind[4]{};
			winrt::com_ptr<ID3D11ComputeShader> savedShader;
			winrt::com_ptr<ID3D11ShaderResourceView> savedInput;
			winrt::com_ptr<ID3D11UnorderedAccessView> savedOutput;
			winrt::com_ptr<ID3D11Buffer> savedParameters;
			context->CSGetShader(savedShader.put(), nullptr, nullptr);
			context->CSGetShaderResources(0, 1, savedInput.put());
			context->CSGetUnorderedAccessViews(0, 1, savedOutput.put());
			context->CSGetConstantBuffers(0, 1, savedParameters.put());
			winrt::com_ptr<ID3D11Buffer> savedBillboard, frame;
			context->CSGetShaderResources(kFieldStart, ARRAYSIZE(fields), fields);
			context->CSGetSamplers(14, ARRAYSIZE(samplers), samplers);
			context->CSGetConstantBuffers(3, ARRAYSIZE(wind), wind);
			context->CSGetConstantBuffers(8, 1, savedBillboard.put());
			context->CSGetConstantBuffers(12, 1, frame.put());
			const SKSE::stl::scope_exit restore([&]() noexcept {
				auto* input = savedInput.get();
				auto* output = savedOutput.get();
				auto* parameters = savedParameters.get();
				context->CSSetConstantBuffers(0, 1, &parameters);
				context->CSSetShaderResources(0, 1, &input);
				context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				context->CSSetShader(savedShader.get(), nullptr, 0);
				context->CSSetShaderResources(kFieldStart, ARRAYSIZE(fields), fields);
				context->CSSetSamplers(14, ARRAYSIZE(samplers), samplers);
				context->CSSetConstantBuffers(3, ARRAYSIZE(wind), wind);
				ID3D11Buffer *lod = savedBillboard.get(), *view = frame.get();
				context->CSSetConstantBuffers(8, 1, &lod);
				context->CSSetConstantBuffers(12, 1, &view);
				Util::SafeReleaseArray(fields);
				Util::SafeReleaseArray(samplers);
				Util::SafeReleaseArray(wind);
			});

			auto& weather = globals::features::wind;
			const auto dispatch = [&](ID3D11ComputeShader* shader, ID3D11ShaderResourceView* source, Parameters params) {
				constants->Update(params);
				ID3D11Buffer *buffer = constants->CB(), *perFrame = *globals::game::perFrame.get();
				ID3D11Buffer* permutation = globals::state->permutationCB->CB();
				context->CSSetConstantBuffers(0, 1, &buffer);
				context->CSSetConstantBuffers(4, 1, &permutation);
				context->CSSetConstantBuffers(12, 1, &perFrame);
				globals::state->BindSharedDataCS(context);
				context->CSSetShaderResources(0, 1, &source);
				context->CSSetUnorderedAccessViews(0, 1, &deformed->uav, nullptr);
				context->CSSetShader(shader, nullptr, 0);
				context->Dispatch((params.count + kRow - 1) / kRow, 1, 1);
				ID3D11UnorderedAccessView* output = nullptr;
				context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				source = nullptr;
				context->CSSetShaderResources(0, 1, &source);
				buffer = nullptr;
				context->CSSetConstantBuffers(0, 1, &buffer);
				context->CSSetShader(nullptr, nullptr, 0);
			};

			globals::state->UpdatePermutationBuffer();
			if (grass) {
				auto& collision = globals::features::grassCollision;
				if (collision.loaded) {
					collision.Update();
					collision.BindDeformationResources(true);
				}
				if (weather.loaded)
					weather.UpdateGrassWindSpring(true);
				const float time = Util::GrassWindPhase();
				const auto& optimized = globals::features::grassOptimizations;
				const bool storm = weather.loaded && optimized.loaded && optimized.settings.Enabled;
				dispatch(grassCS, grass.get(), { scene.First(), UINT(scene.grass.size()), 0, UINT(storm), time, storm ? weather.GrassStormPhase(time) : time, Util::GrassWindIntensity(), float(WindStorm::kStormTimerWrap) });
			}
			const bool animate = trunk || billboard;
			if (trees && (animate || treesAnimated || !build.SourceAccelerationStructureData)) {
				treesAnimated = animate;
				if (trunk)
					weather.UpdateTreeWindSpring(true);
				if (globals::features::treeWind.loaded)
					globals::features::treeWind.BindBillboardCS(context);
				dispatch(treeCS, trees.get(), { scene.First() + UINT(scene.grass.size()), UINT(scene.trees.size()), UINT(trunk) });
			}
		}

		D3D12_GPU_VIRTUAL_ADDRESS Refit(ID3D12GraphicsCommandList4* commands)
		{
			using Barrier = CD3DX12_RESOURCE_BARRIER;
			auto* texture = deformed->resource.get();
			const D3D12_RESOURCE_BARRIER start[]{
				Barrier::UAV(acceleration.get()),
				Barrier::UAV(scratch.get()),
				Barrier::Transition(texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
				Barrier::Transition(instances.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
			};
			commands->ResourceBarrier(UINT(std::size(start)), start);
			const CD3DX12_TEXTURE_COPY_LOCATION src(texture, 0), dst(instances.get(), layout);
			commands->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			if (!build.SourceAccelerationStructureData && fixed)
				commands->CopyBufferRegion(instances.get(), uint64_t(layout.Footprint.Height) * kPitch, fixed.get(), 0, fixed->GetDesc().Width);
			const D3D12_RESOURCE_BARRIER ready[]{
				Barrier::Transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
				Barrier::Transition(instances.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			};
			commands->ResourceBarrier(UINT(std::size(ready)), ready);
			commands->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
			const D3D12_RESOURCE_BARRIER done[]{
				Barrier::UAV(acceleration.get()),
				Barrier::Transition(instances.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON)
			};
			commands->ResourceBarrier(UINT(std::size(done)), done);
			build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
			build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
			return build.DestAccelerationStructureData;
		}
	};

	D3D12_GPU_VIRTUAL_ADDRESS IlluminationMotion::Record(const GraphicsBackend& backend,
		const std::shared_ptr<const TopLevel>& scene, ID3D12GraphicsCommandList4* commands, Pose& pose)
	{
		ZoneScopedN("DX12.Illumination.Motion");
		auto& [current, last] = pose;
		const auto& source = scene->vegetation;
		const auto unmodified = scene->acceleration->GetGPUVirtualAddress();
		const bool trunk = source && source->hasTrunks && globals::features::wind.loaded && globals::features::wind.settings.enableTrunkBend;
		const bool billboard = source && source->hasBillboards && globals::features::treeWind.loaded && globals::features::treeWind.settings.Enabled;
		if (!source || (source->grass.empty() && !trunk && !billboard)) {
			last.reset();
			current.reset();
			return unmodified;
		}
		try {
			shaders.Update([this](Util::AsyncShaderSet& set) {
				Util::AsyncShaderSet::Defines grassDefines{ { "ILLUMINATION_GRASS", nullptr } };
				if (globals::features::grassCollision.loaded)
					grassDefines.emplace_back("GRASS_COLLISION", nullptr);
				set.Add<ID3D11ComputeShader>(grass, kShader, std::move(grassDefines));
				Util::AsyncShaderSet::Defines treeDefines;
				if (globals::features::treeWind.loaded)
					treeDefines.emplace_back("TREE_WIND", nullptr);
				set.Add<ID3D11ComputeShader>(trees, kShader, std::move(treeDefines));
			});
			if ((!source->grass.empty() && !grass) || (!source->trees.empty() && !trees))
				return unmodified;
			if (!current || last.lock() != scene) {
				last = scene;
				current = std::make_shared<Resources>(backend, *source, current.get());
			}
			if (current) {
				current->Sample(*source, grass.get(), trees.get(), trunk, billboard);
					return current->Refit(commands);
			}
		} catch (const std::exception& error) {
			current.reset();
			logger::warn("[Raytraced Illumination] {}. Using vegetation rest pose.", error.what());
		}
		return unmodified;
	}
}
