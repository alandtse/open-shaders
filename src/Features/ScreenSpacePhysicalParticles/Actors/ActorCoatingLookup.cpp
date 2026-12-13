#include "ActorCoatings.h"
#include "Features/ScreenSpacePhysicalParticles/Collision/ActorCollisionProvider.h"
#include "Globals.h"
#include "GpuPass.h"
#include "Profiler.h"
#include "Utils/D3D.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

namespace ScreenSpacePhysicalParticles
{
	ActorCoatings& ActorCoatings::GetSingleton()
	{
		static ActorCoatings instance;
		return instance;
	}
	void ActorCoatings::Gather(RE::Actor* actor, std::vector<Pose>& output)
	{
		if (!actor || output.size() >= kSurfaces)
			return;
		using HeadPart = RE::BGSHeadPart::HeadPartType;
		const RE::NiAVObject* excluded[]{ actor->GetHeadPartObject(HeadPart::kHair), actor->GetHeadPartObject(HeadPart::kFacialHair), actor->GetHeadPartObject(HeadPart::kEyes), actor->GetHeadPartObject(HeadPart::kEyebrows) };
		const auto visit = [&](RE::BSGeometry* geometry) {
			using Control = RE::BSVisit::BSVisitControl;
			if (output.size() >= kSurfaces)
				return Control::kStop;
			for (const RE::NiAVObject* node = geometry; node; node = node->parent)
				if (std::ranges::find(excluded, node) != std::end(excluded))
					return Control::kContinue;
			auto& data = geometry->GetGeometryRuntimeData();
			auto* property = data.shaderProperty.get();
			if (!geometry->AsTriShape() || !property || property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get() || !data.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_UV))
				return Control::kContinue;
			auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(property->material);
			if (!material || material->GetType() != RE::BSShaderMaterial::Type::kLighting)
				return Control::kContinue;
			const auto feature = material->GetFeature();
			if (feature == RE::BSShaderMaterial::Feature::kHairTint || feature == RE::BSShaderMaterial::Feature::kEye || property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kHairTint, RE::BSShaderProperty::EShaderPropertyFlag::kEyeReflect) || property->flags.none(RE::BSShaderProperty::EShaderPropertyFlag::kZBufferWrite))
				return Control::kContinue;
			if (data.alphaProperty && data.alphaProperty->GetAlphaBlending())
				return Control::kContinue;
			Pose pose;
			pose.geometry.reset(geometry);
			pose.skin = data.skinInstance;
			if (pose.skin)
				pose.skinPartition = pose.skin->skinPartition;
			pose.root.reset(actor->Get3D(false));
			pose.actor = actor->GetHandle().native_handle();
			if (actor->IsInWater() && std::isfinite(actor->GetWaterHeight()))
				pose.waterHeight = actor->GetWaterHeight();
			pose.textureTransform = float4{ material->texCoordScale[0].x, material->texCoordScale[0].y, material->texCoordOffset[0].x, material->texCoordOffset[0].y };
			pose.alpha = material->materialAlpha;
			if (data.alphaProperty && data.alphaProperty->GetAlphaTesting()) {
				pose.alphaFunction = (data.alphaProperty->alphaFlags >> 10) & 7;
				pose.alphaThreshold = data.alphaProperty->alphaThreshold / 255.0F;
			}
			if (material->diffuseTexture && material->diffuseTexture->rendererTexture)
				pose.diffuse.copy_from(reinterpret_cast<ID3D11ShaderResourceView*>(material->diffuseTexture->rendererTexture->resourceView));
			if (pose.alphaFunction && !pose.diffuse)
				return Control::kContinue;
			output.push_back(std::move(pose));
			return Control::kContinue;
		};
		RE::BSVisit::TraverseScenegraphGeometries(actor->Get3D(false), visit);
	}
	void ActorCoatings::Submit(std::vector<Pose>&& input, std::vector<Resident>&& retained)
	{
		poses = std::move(input);
		residents = std::move(retained);
		residentActorCount = static_cast<UINT>(residents.size());
		for (std::size_t i = 0; i < residentDiagnostics.size(); ++i)
			residentDiagnostics[i] = i < residents.size() ? (std::uint64_t(residents[i].collisionIndex) << 32) | residents[i].formID : 0;
		if (coatings)
			Reconcile();
	}
	std::uint32_t ActorCoatings::AcquireMesh(const Pose& pose)
	{
		auto* data = pose.skin ? pose.skin->skinData.get() : nullptr;
		auto* unique = !data || !pose.skinPartition || pose.geometry->GetType() == RE::BSGeometry::Type::kDynamicTriShape ? pose.geometry.get() : nullptr;
		const auto matches = [&](const Mesh& mesh) {
			return mesh.references && !std::ranges::any_of(surfaces, [&](const Surface& surface) {
				return surface.geometry && surface.actor == pose.actor && surface.mesh == static_cast<UINT>(&mesh - meshes.data());
			}) && mesh.skinData.get() == data &&
			       mesh.partition == pose.skinPartition && mesh.uniqueGeometry.get() == unique && mesh.alphaFunction == pose.alphaFunction && (!pose.alphaFunction || (mesh.diffuse == pose.diffuse && mesh.alphaThreshold == pose.alphaThreshold && mesh.alpha == pose.alpha && std::memcmp(&mesh.textureTransform, &pose.textureTransform, sizeof(float4)) == 0));
		};
		auto found = std::ranges::find_if(meshes, matches);
		if (found == meshes.end()) {
			found = std::ranges::find_if(meshes, [](const Mesh& mesh) { return mesh.references == 0; });
			if (found == meshes.end())
				return Core::kInvalidRoute;
			const auto meshID = static_cast<UINT>(found - meshes.begin());
			for (UINT i = 0; i < kLookups; ++i)
				if (std::ranges::find(lookups[i].key.meshes, meshID) != lookups[i].key.meshes.end()) {
					ClearLookup(i);
					lookups[i] = {};
				}
			*found = {};
			found->skinData.reset(data);
			found->partition = pose.skinPartition;
			found->uniqueGeometry.reset(unique);
			found->diffuse = pose.alphaFunction ? pose.diffuse : nullptr;
			found->textureTransform = pose.textureTransform;
			found->alphaFunction = pose.alphaFunction;
			found->alphaThreshold = pose.alphaThreshold;
			found->alpha = pose.alpha;
		}
		++found->references;
		return static_cast<std::uint32_t>(found - meshes.begin());
	}

	void ActorCoatings::ReconcileLookups(std::uint32_t changedActors)
	{
		for (UINT actor = 0; actor < SSPP_ACTOR_COLLISION_ACTORS; ++actor) {
			if (!(changedActors & (1U << actor)))
				continue;
			for (UINT cap = 0; cap < SSPP_ACTOR_CAPSULES; ++cap)
				lookupKeys[actor * SSPP_ACTOR_CAPSULES + cap] = {};
			for (auto& surface : surfaces) {
				if (!surface.geometry || surface.actorIndex != actor)
					continue;
				surface.capsules = 0;
				const auto pose = std::ranges::find_if(poses, [&](const Pose& p) { return p.geometry == surface.geometry; });
				if (pose == poses.end() || !pose->reference)
					continue;
				const auto& reference = pose->reference->actor;
				for (UINT cap = 0; cap < reference.capsuleCount; ++cap) {
					if (reference.capsules[cap].radius <= 0)
						continue;
					surface.capsules |= 1U << cap;
					auto& key = lookupKeys[actor * SSPP_ACTOR_CAPSULES + cap];
					key.skeleton = pose->skeleton;
					key.capsule = cap;
					key.meshes.push_back(surface.mesh);
					key.references.emplace_back(surface.mesh, pose->reference->key);
				}
			}
		}
		for (auto& key : lookupKeys) {
			std::ranges::sort(key.references, {}, [](const auto& entry) { return entry.first; });
			std::ranges::sort(key.meshes);
			key.meshes.erase(std::unique(key.meshes.begin(), key.meshes.end()), key.meshes.end());
		}
		for (auto& entry : lookups) entry.used = false;
		lookupSlots.fill(Core::kInvalidRoute);
		for (UINT i = 0; i < kLookups; ++i) {
			if (lookupKeys[i].meshes.empty())
				continue;
			auto found = std::ranges::find_if(lookups, [&](const Lookup& entry) { return entry.key == lookupKeys[i]; });
			if (found != lookups.end()) {
				found->used = true;
				lookupSlots[i] = static_cast<UINT>(found - lookups.begin());
			}
		}
		for (UINT i = 0; i < kLookups; ++i)
			if (!lookups[i].used && !lookups[i].key.meshes.empty()) {
				ClearLookup(i);
				lookups[i] = {};
			}
		for (UINT i = 0; i < kLookups; ++i) {
			if (lookupKeys[i].meshes.empty() || lookupSlots[i] != Core::kInvalidRoute)
				continue;
			auto found = std::ranges::find_if(lookups, [&](const Lookup& entry) { return entry.used && entry.key == lookupKeys[i]; });
			if (found == lookups.end())
				found = std::ranges::find_if(lookups, [](const Lookup& entry) { return !entry.used; });
			found->key = lookupKeys[i];
			found->used = true;
			lookupSlots[i] = static_cast<UINT>(found - lookups.begin());
		}
		EnsureLookup();
		std::array<UINT, SSPP_ACTOR_COLLISION_ACTORS * kSurfaces> mapping;
		mapping.fill(Core::kInvalidRoute);
		for (UINT slot = 0; slot < kSurfaces; ++slot) {
			const auto& surface = surfaces[slot];
			if (surface.geometry && surface.actorIndex < SSPP_ACTOR_COLLISION_ACTORS)
				mapping[surface.actorIndex * kSurfaces + surface.mesh] = slot;
		}
		auto* context = globals::d3d::context;
		context->UpdateSubresource(lookupBindings->resource.get(), 0, nullptr, lookupSlots.data(), 0, 0);
		context->UpdateSubresource(meshBindings->resource.get(), 0, nullptr, mapping.data(), 0, 0);
		sharedMeshes = static_cast<UINT>(std::ranges::count_if(meshes, [](const Mesh& mesh) { return mesh.references != 0; }));
		sharedLookups = static_cast<UINT>(std::ranges::count_if(lookups, [](const Lookup& entry) { return entry.used; }));
		for (auto& mesh : meshes)
			if (!mesh.references)
				mesh = {};
	}

	void ActorCoatings::ClearLookup(std::uint32_t slot)
	{
		lookups[slot].ready = false;
		if (slot >= lookupCapacity.load())
			return;
		const float empty[4]{};
		globals::d3d::context->ClearRenderTargetView(lookupRTVs[slot].get(), empty);
		++lookupBuilds;
	}
	void ActorCoatings::Reset()
	{
		poses.clear();
		residents.clear();
		residentActorCount = 0;
		resolveDelta = 0;
		drawCount = occupied = 0;
		captureOpen = false;
		drawGeometry = nullptr;
		InvalidateLookup();
		lookupSRV = nullptr;
		lookupRTV = nullptr;
		lookup = nullptr;
		lookupDSV = nullptr;
		lookupDepth = nullptr;
		lookupRTVs = {};
		lookupCapacity = sharedMeshes = sharedLookups = 0;
		generatedUVBytes = 0;
		meshWorkPending = false;
		lookups = {};
		meshes = {};
		lookupKeys = {};
		lookupSlots.fill(Core::kInvalidRoute);
		surfaceSlots.clear();
		for (auto& surface : surfaces) {
			const auto generation = surface.generation;
			surface = {};
			surface.generation = generation;
		}
		if (surfaceBuffer)
			UploadSurfaces();
		if (activity) {
			const UINT zero[4]{};
			globals::d3d::context->ClearUnorderedAccessViewUint(activity->uav.get(), zero);
		}
		if (deposits) {
			const UINT zero[4]{};
			globals::d3d::context->ClearUnorderedAccessViewUint(deposits->uav.get(), zero);
		}
		if (lastProduced) {
			const UINT zero[4]{};
			globals::d3d::context->ClearUnorderedAccessViewUint(lastProduced->uav.get(), zero);
		}
		for (auto& value : published) value = 0;
		required = false;
	}
	void ActorCoatings::InvalidateLookup()
	{
		if (!lookupRTV)
			return;
		const float empty[4]{};
		globals::d3d::context->ClearRenderTargetView(lookupRTV.get(), empty);
		globals::d3d::context->ClearDepthStencilView(lookupDSV.get(), D3D11_CLEAR_DEPTH, 1, 0);
		for (auto& entry : lookups) entry.ready = false;
		++lookupBuilds;
	}
	void ActorCoatings::ClearShaderCache()
	{
		referenceVS = nullptr;
		lookupGS = nullptr;
		lookupPS = nullptr;
		mapCS = nullptr;
		ageCS = nullptr;
		InvalidateLookup();
	}
	void ActorCoatings::Setup()
	{
		auto* device = globals::d3d::device;
		if (!referenceVS)
			referenceVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(LR"(Data\Shaders\ScreenSpacePhysicalParticles\Actors\ActorReferenceVS.hlsl)", { { "VSHADER", "1" } }, "vs_5_0", "main")));
		if (!referenceCapsules) {
			constexpr UINT records = SSPP_ACTOR_COLLISION_ACTORS * sizeof(ActorCollisionProvider::ActorGPU) / sizeof(float4);
			referenceCapsules = std::make_unique<Buffer>(StructuredBufferDesc<float4>(records, false, false), nullptr, "SSPP::ReferenceCapsules");
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			view.Buffer.NumElements = records;
			referenceCapsules->CreateSRV(view);
		}
		const auto lookupPath = LR"(Data\Shaders\ScreenSpacePhysicalParticles\Actors\ActorLookup.hlsl)";
		if (!lookupGS)
			lookupGS.attach(static_cast<ID3D11GeometryShader*>(Util::CompileShader(lookupPath, { { "LOOKUPGS", "1" } }, "gs_5_0", "CaptureGS")));
		if (!lookupPS)
			lookupPS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(lookupPath, { { "LOOKUPPS", "1" } }, "ps_5_0", "CapturePS")));
		if (constants)
			return;
		constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Constants>(), "SSPP::ActorLookup");
		D3D11_RASTERIZER_DESC rd{};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_NONE;
		rd.DepthClipEnable = true;
		DX::ThrowIfFailed(device->CreateRasterizerState(&rd, raster.put()));
		Util::SetResourceName(raster.get(), "SSPP::CoatingRaster");
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&sd, sampler.put()));
		Util::SetResourceName(sampler.get(), "SSPP::CoatingSampler");
	}
	void ActorCoatings::Capture()
	{
		queuedUnwrapReadback = false;
		captureOpen = false;
		drawGeometry = nullptr;
		drawCount = 0;
		published[2] = published[3] = 0;
		if (!captureRequired || poses.empty() || !IsReady())
			return;
		frameConstants.originRange = float4{};
		frameConstants.forward = float4{ 0, 1, 0, 0 };
		frameConstants.cameraOffset = float4{};
		++frame;
		captureOpen = true;
		UINT built = 0;
		for (UINT slot = 0; slot < lookupCapacity.load() && built < 4; ++slot) {
			auto& entry = lookups[slot];
			if (!entry.used || entry.ready || !std::ranges::any_of(entry.key.meshes, [&](UINT mesh) {
					return std::ranges::any_of(meshes[mesh].draws, [](const DrawRange& draw) { return bool(draw.coordinates); });
				}))
				continue;
			const auto binding = std::ranges::find(lookupSlots, slot);
			if (binding == lookupSlots.end())
				continue;
			const UINT actor = static_cast<UINT>(binding - lookupSlots.begin()) / SSPP_ACTOR_CAPSULES;
			globals::d3d::context->ClearDepthStencilView(lookupDSV.get(), D3D11_CLEAR_DEPTH, 1, 0);
			ClearLookup(slot);
			for (const auto& pose : poses) {
				if (pose.actorIndex != actor || pose.slot >= kSurfaces || !pose.reference ||
					!(surfaces[pose.slot].capsules & (1U << entry.key.capsule)))
					continue;
				for (auto& draw : meshes[surfaces[pose.slot].mesh].draws)
					if (draw.coordinates)
						CaptureReferenceDraw(pose, draw, entry.key.capsule, slot);
			}
			entry.ready = true;
			++built;
		}
	}

	void ActorCoatings::CaptureReferenceDraw(const Pose& pose, DrawRange& draw, UINT capsule, UINT lookupSlot)
	{
		if (!referenceVS || !pose.reference)
			return;
		auto* context = globals::d3d::context;
		auto& surface = surfaces[pose.slot];
		CS_GPU_PASS("SSPP::CoatingLookupBuild");
		winrt::com_ptr<ID3D11VertexShader> oldVS;
		winrt::com_ptr<ID3D11InputLayout> oldLayout;
		winrt::com_ptr<ID3D11Buffer> oldIndex, oldVSCB;
		winrt::com_ptr<ID3D11ShaderResourceView> oldCoordinates, oldPositions;
		DXGI_FORMAT oldIndexFormat{};
		UINT oldIndexOffset{};
		D3D11_PRIMITIVE_TOPOLOGY oldTopology{};
		context->VSGetShader(oldVS.put(), nullptr, nullptr);
		context->IAGetInputLayout(oldLayout.put());
		context->IAGetIndexBuffer(oldIndex.put(), &oldIndexFormat, &oldIndexOffset);
		context->IAGetPrimitiveTopology(&oldTopology);
		context->VSGetConstantBuffers(13, 1, oldVSCB.put());
		context->VSGetShaderResources(123, 1, oldPositions.put());
		context->GSGetShaderResources(123, 1, oldCoordinates.put());
		winrt::com_ptr<ID3D11GeometryShader> oldGS;
		winrt::com_ptr<ID3D11PixelShader> oldPS;
		winrt::com_ptr<ID3D11Buffer> oldGSCB, oldPSCB;
		ID3D11ShaderResourceView* oldTextures[6]{};
		winrt::com_ptr<ID3D11ShaderResourceView> oldAtlas, oldVolumes, oldPSVolumes, oldBindings;
		winrt::com_ptr<ID3D11UnorderedAccessView> oldActivity;
		winrt::com_ptr<ID3D11Predicate> oldPredicate;
		BOOL oldPredicateValue{};
		winrt::com_ptr<ID3D11SamplerState> oldSampler;
		winrt::com_ptr<ID3D11RasterizerState> oldRaster;
		winrt::com_ptr<ID3D11DepthStencilState> oldDepth;
		winrt::com_ptr<ID3D11BlendState> oldBlend;
		winrt::com_ptr<ID3D11DepthStencilView> oldDSV;
		ID3D11RenderTargetView* oldRTVs[8]{};
		D3D11_VIEWPORT oldViews[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
		UINT viewCount = std::size(oldViews), stencil{}, mask{};
		float blend[4]{};
		context->GSGetShader(oldGS.put(), nullptr, nullptr);
		context->PSGetShader(oldPS.put(), nullptr, nullptr);
		context->GSGetConstantBuffers(0, 1, oldGSCB.put());
		context->PSGetConstantBuffers(0, 1, oldPSCB.put());
		context->PSGetShaderResources(0, 6, oldTextures);
		context->PSGetShaderResources(kMaterialViewSlot + 1, 1, oldAtlas.put());
		context->GSGetShaderResources(6, 1, oldVolumes.put());
		context->GSGetShaderResources(18, 1, oldBindings.put());
		context->PSGetShaderResources(6, 1, oldPSVolumes.put());
		context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 2, 1, oldActivity.put());
		context->GetPredication(oldPredicate.put(), &oldPredicateValue);
		context->PSGetSamplers(0, 1, oldSampler.put());
		context->RSGetState(oldRaster.put());
		context->RSGetViewports(&viewCount, oldViews);
		context->OMGetRenderTargets(8, oldRTVs, oldDSV.put());
		context->OMGetDepthStencilState(oldDepth.put(), &stencil);
		context->OMGetBlendState(oldBlend.put(), blend, &mask);
		Constants c = frameConstants;
		c.textureTransform = pose.textureTransform;
		c.surface = { surface.mesh, 0, capsule, pose.actorIndex };
		c.alphaFunction = pose.alphaFunction;
		c.alphaThreshold = pose.alphaThreshold;
		c.alpha = pose.alpha;
		constants->Update(c);
		auto* cb = constants->CB();
		ID3D11ShaderResourceView* textures[]{ pose.diffuse.get(), nullptr, nullptr, nullptr, nullptr, nullptr };
		ID3D11ShaderResourceView* nullView{};
		context->PSSetShaderResources(kMaterialViewSlot + 1, 1, &nullView);
		auto* sample = sampler.get();
		auto* target = lookupRTVs[lookupSlot].get();
		context->GSSetShader(lookupGS.get(), nullptr, 0);
		context->PSSetShader(lookupPS.get(), nullptr, 0);
		context->GSSetConstantBuffers(0, 1, &cb);
		context->PSSetConstantBuffers(0, 1, &cb);
		context->PSSetShaderResources(0, 6, textures);
		constexpr UINT kRecordBytes = sizeof(ActorCollisionProvider::ActorGPU);
		const UINT firstRecord = pose.actorIndex * kRecordBytes;
		const D3D11_BOX referenceRange{ firstRecord, 0, 0, firstRecord + kRecordBytes, 1, 1 };
		context->UpdateSubresource(referenceCapsules->resource.get(), 0, &referenceRange, &pose.reference->actor, 0, 0);
		auto* volumes = referenceCapsules->srv.get();
		context->GSSetShaderResources(6, 1, &volumes);
		auto* bindings = LookupBindingsSRV();
		context->GSSetShaderResources(18, 1, &bindings);
		context->PSSetShaderResources(6, 1, &volumes);
		context->PSSetSamplers(0, 1, &sample);
		context->OMSetRenderTargets(1, &target, lookupDSV.get());
		context->OMSetDepthStencilState(lookupDepthState.get(), 0);
		context->OMSetBlendState(nullptr, nullptr, ~0U);
		context->RSSetState(raster.get());
		const D3D11_VIEWPORT view{ 0, 0, SSPP_LOOKUP_WIDTH, SSPP_LOOKUP_HEIGHT, 0, 1 };
		context->RSSetViewports(1, &view);
		context->IASetInputLayout(nullptr);
		context->IASetIndexBuffer(draw.indices.get(), draw.indexFormat, draw.offset);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		context->VSSetShader(referenceVS.get(), nullptr, 0);
		const std::array<UINT, 4> coordinateSettings{ 1, draw.firstVertex, 0, 0 };
		coordinateCB->Update(coordinateSettings);
		auto* coordinateConstants = coordinateCB->CB();
		context->VSSetConstantBuffers(13, 1, &coordinateConstants);
		PrepareVertices(draw);
		auto* positions = draw.bindPositions.get();
		context->VSSetShaderResources(123, 1, &positions);
		auto* coordinates = draw.coordinates.get();
		context->GSSetShaderResources(123, 1, &coordinates);
		context->SetPredication(nullptr, false);
		context->DrawIndexed(draw.count, draw.start, draw.base);
		context->VSSetShader(oldVS.get(), nullptr, 0);
		context->IASetInputLayout(oldLayout.get());
		context->IASetIndexBuffer(oldIndex.get(), oldIndexFormat, oldIndexOffset);
		context->IASetPrimitiveTopology(oldTopology);
		coordinateConstants = oldVSCB.get();
		context->VSSetConstantBuffers(13, 1, &coordinateConstants);
		positions = oldPositions.get();
		context->VSSetShaderResources(123, 1, &positions);
		coordinates = oldCoordinates.get();
		context->GSSetShaderResources(123, 1, &coordinates);
		ID3D11UnorderedAccessView* nullUAV{};
		context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 2, 1, &nullUAV, nullptr);
		context->SetPredication(oldPredicate.get(), oldPredicateValue);
		++drawCount;
		UINT restoredTargets = 0;
		for (UINT i = 0; i < 8; ++i)
			if (oldRTVs[i])
				restoredTargets = i + 1;
		context->OMSetRenderTargets(restoredTargets, oldRTVs, oldDSV.get());
		if (oldActivity) {
			auto* active = oldActivity.get();
			context->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, 2, 1, &active, nullptr);
		}
		for (auto* oldTarget : oldRTVs)
			if (oldTarget)
				oldTarget->Release();
		context->OMSetDepthStencilState(oldDepth.get(), stencil);
		context->OMSetBlendState(oldBlend.get(), blend, mask);
		context->RSSetState(oldRaster.get());
		context->RSSetViewports(viewCount, oldViews);
		context->GSSetShader(oldGS.get(), nullptr, 0);
		context->PSSetShader(oldPS.get(), nullptr, 0);
		cb = oldGSCB.get();
		context->GSSetConstantBuffers(0, 1, &cb);
		cb = oldPSCB.get();
		context->PSSetConstantBuffers(0, 1, &cb);
		context->PSSetShaderResources(0, 6, oldTextures);
		auto* psVolumes = oldPSVolumes.get();
		context->PSSetShaderResources(6, 1, &psVolumes);
		bindings = oldBindings.get();
		context->GSSetShaderResources(18, 1, &bindings);
		volumes = oldVolumes.get();
		context->GSSetShaderResources(6, 1, &volumes);
		for (auto* texture : oldTextures)
			if (texture)
				texture->Release();
		auto* atlas = oldAtlas.get();
		context->PSSetShaderResources(kMaterialViewSlot + 1, 1, &atlas);
		sample = oldSampler.get();
		context->PSSetSamplers(0, 1, &sample);
	}

	void ActorCoatings::FinishCapture()
	{
		FinishUnwraps();
		captureOpen = false;
		drawGeometry = nullptr;
		published[2] = drawCount;
		published[3] = IsReady();
		published[4] = frame;
		if (coatings && dumpRequested.exchange(false)) {
			Resolve(true);
			if (auto directory = SKSE::log::log_directory()) {
				*directory /= "SSPP-actors";
				std::filesystem::create_directories(*directory);
				const auto hr = Util::SaveTextureToFile(globals::d3d::device, globals::d3d::context, *directory / "coatings.dds", coatings.get());
				if (FAILED(hr))
					logger::warn("[SSPP] Coating dump failed: {:08X}", static_cast<unsigned>(hr));
				Core::ParticleRuntime::GetSingleton().DumpActorCollisionInputs(*directory);
				auto names = nlohmann::json::array();
				for (std::uint32_t slot = 0; slot < surfaceCapacity.load(); ++slot) {
					const auto& surface = surfaces[slot];
					if (!surface.geometry)
						continue;
					const auto owner = std::ranges::find_if(residents, [&](const Resident& resident) { return resident.actor == surface.actor; });
					names.push_back({ { "slice", slot },
						{ "geometry", surface.geometry->name.c_str() ? surface.geometry->name.c_str() : "" },
						{ "formID", owner != residents.end() ? std::format("{:08X}", owner->formID) : std::string{} } });
				}
				std::ofstream(*directory / "slices.json") << names.dump(1);
				const auto saveBuffer = [&](const char* name, const Buffer& buffer) {
					D3D11_BUFFER_DESC desc{};
					buffer.resource->GetDesc(&desc);
					desc.BindFlags = desc.MiscFlags = desc.StructureByteStride = 0;
					desc.Usage = D3D11_USAGE_STAGING;
					desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
					winrt::com_ptr<ID3D11Buffer> staging;
					if (FAILED(globals::d3d::device->CreateBuffer(&desc, nullptr, staging.put())))
						return;
					Util::SetResourceName(staging.get(), "SSPP::CoatingDumpStaging %s", name);
					auto* context = globals::d3d::context;
					context->CopyResource(staging.get(), buffer.resource.get());
					D3D11_MAPPED_SUBRESOURCE mapped{};
					if (SUCCEEDED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
						std::ofstream output(*directory / name, std::ios::binary);
						output.write(static_cast<const char*>(mapped.pData), desc.ByteWidth);
						context->Unmap(staging.get(), 0);
					}
				};
				saveBuffer("brush-counts.bin", *counts);
				saveBuffer("coating-activity.bin", *activity);
				saveBuffer("lookup-deposits.bin", *deposits);
				saveBuffer("lookup-bindings.bin", *lookupBindings);
				saveBuffer("mesh-bindings.bin", *meshBindings);
				saveBuffer("surfaces.bin", *surfaceBuffer);
				for (auto* provider : channelProviders)
					if (provider)
						provider->DumpCoatingDiagnostics(*directory);
				Util::SaveTextureToFile(globals::d3d::device, globals::d3d::context, *directory / "capsule-uv-lut.dds", lookup.get());
				nlohmann::json rows = nlohmann::json::array();
				for (unsigned i = 0; i < kSurfaces; ++i)
					if (surfaces[i].geometry)
						rows.push_back({ { "slot", i }, { "generation", surfaces[i].generation }, { "actor", surfaces[i].actor }, { "mesh", surfaces[i].geometry->name.c_str() }, { "decayScale", { decayScales[i].x, decayScales[i].y } }, { "meshTemplate", surfaces[i].mesh }, { "actorIndex", surfaces[i].actorIndex }, { "capsuleMask", surfaces[i].capsules }, { "drawRanges", meshes[surfaces[i].mesh].draws.size() } });
				std::ofstream file(*directory / "surfaces.json");
				file << nlohmann::json{ { "projection", "capsule-uv-lut" }, { "lookupWidth", SSPP_LOOKUP_WIDTH }, { "lookupHeight", SSPP_LOOKUP_HEIGHT }, { "lookupPacked", true }, { "capsulesPerActor", SSPP_ACTOR_CAPSULES }, { "lookupBuilds", lookupBuilds.load() }, { "frame", frame }, { "surfaces", rows }, { "brushCapacity", kBrushes } }.dump(2);
				logger::info("[SSPP] Actor paint diagnostics: {} submitted draws, {}", drawCount, directory->string());
			}
		}
	}
}
