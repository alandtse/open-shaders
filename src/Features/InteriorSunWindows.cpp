#include "InteriorSun.h"
#include "InteriorSun/DepthExtension.h"
#include "InteriorSun/WindowFiles.h"
#include "InteriorSunOpenings.h"

#include "Buffer.h"
#include "DX12/DX12Control.h"
#include "EngineFixes/ShadowCascadeCacheFix.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/DevBenchUx.h"
#include "Utils/ExternalEmittance.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Game.h"

#define I18N_KEY_PREFIX "feature.interior_sun."

namespace
{
	// Mirrors the NearEntry/FarEntry/DistantEntry and CasterEntry registers in Common/WindowShadow.hlsli.
	constexpr UINT kReceiverSlot = 47;
	constexpr UINT kCasterSlot = 69;
	constexpr size_t kCascadeCount = 3;
	constexpr auto kShader = L"Data\\Shaders\\InteriorSun\\WindowShadow.hlsl";
	constexpr wchar_t kUtilityShader[] = L"Data\\Shaders\\Utility.hlsl";
	constexpr auto kRescanInterval = std::chrono::seconds(2);

	struct Pane
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		RE::NiSourceTexturePtr mask;
		std::string sourcePath;
		bool transmitOnly{};
	};

	struct LoadedReference
	{
		RE::NiPointer<RE::NiAVObject> root;
		std::vector<Pane> panes;
		std::vector<RE::NiPointer<RE::BSGeometry>> shell;
		std::string meshPath;
		bool seen{};
	};

	struct WindowTextureRule
	{
		RE::NiSourceTexturePtr mask;
		std::string maskPath;
		bool useDiffuseMask{};
		bool transmitOnly{};
		std::optional<std::vector<std::string>> whitelist;
		std::vector<std::string> blacklist;

		bool Matches(const std::string& mesh) const
		{
			return (!whitelist || std::ranges::find(*whitelist, mesh) != whitelist->end()) &&
			       std::ranges::find(blacklist, mesh) == blacklist.end();
		}
	};

	struct alignas(16) PaneConstants
	{
		float alphaReference;
		uint32_t transmitOnly;
		float padding[2]{};
		DirectX::XMFLOAT4X4 worldViewProj;
		float4 uvTransform;
	};

	struct Cascade
	{
		winrt::com_ptr<ID3D11RenderTargetView> rtv;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		UINT width{}, height{};
		bool written{};
		bool held{};           // the entries match the depth the shadow map slice currently holds
		uint32_t drawCount{};  // the shadow map draw the entries were made for
		bool detectOpenings{};
		InteriorSunOpenings::Projection openings;
		std::unordered_set<const RE::BSGeometry*> skippedCasters;
	};

	struct Pipeline
	{
		winrt::com_ptr<ID3DBlob> bytecode;
		winrt::com_ptr<ID3D11VertexShader> paneVS, nativeCameraPaneVS, fullscreenVS;
		winrt::com_ptr<ID3D11PixelShader> panePS, initializePS, opaquePS;
		winrt::com_ptr<ID3D11RasterizerState> raster;
		winrt::com_ptr<ID3D11BlendState> furthestPane;
		winrt::com_ptr<ID3D11DepthStencilState> writeDepth, restrictDepth;
		std::array<winrt::com_ptr<ID3D11SamplerState>, 4> samplers;
		std::unique_ptr<ConstantBuffer> constants;
		std::unordered_map<UINT, winrt::com_ptr<ID3D11InputLayout>> layouts;
		std::array<std::unordered_map<uint32_t, winrt::com_ptr<ID3D11PixelShader>>, 2> utilityCasters;

		Util::AsyncShaderSet shaders;

		bool Initialize();
		bool NativeCameraPaneReady();
		ID3D11InputLayout* Layout(UINT uvOffset);
		ID3D11PixelShader* UtilityCaster(const RE::BSShader& shader, uint32_t descriptor, bool opaque);
	};

	struct WindowState
	{
		std::unordered_map<std::string, WindowTextureRule> masks;
		std::vector<Pane> panes;
		std::unordered_map<RE::FormID, LoadedReference> references;
		std::unordered_set<const RE::BSGeometry*> geometries;
		std::array<Cascade, kCascadeCount> cascades;
		std::optional<std::array<std::array<Cascade, 2>, kCascadeCount>> vrWorkingEntries;
		Cascade volumetricCasterEntry;
		Cascade mergedEntry;
		InteriorSunOpenings::Detector detector;
		float3 shellMin{}, shellMax{};
		std::unique_ptr<InteriorSunOpenings::ShadowMapPreview> preview;
		RE::TESObjectCELL* cell{};
		std::chrono::steady_clock::time_point nextScan{};
		Pipeline pipeline;
		bool detectionFailed{};
		bool scannedLoadedCell{};
		bool failed{}, shadowPhase{}, casterBound{};
		UINT boundReceiverCascades{};
		UINT target{}, slice{};
		Cascade* current{};
		uint32_t idleFrames{};
		winrt::com_ptr<ID3D11PixelShader> savedPS;
		ID3D11PixelShader* overridePS{};
	};
	WindowState windows;
	thread_local bool renderThread = false;

	void BindReceivers(ID3D11ShaderResourceView* const (&entries)[kCascadeCount])
	{
		auto context = globals::d3d::context;
		context->PSSetShaderResources(kReceiverSlot, UINT(kCascadeCount), entries);
		context->CSSetShaderResources(kReceiverSlot, UINT(kCascadeCount), entries);
	}

	bool ReadMeshList(const json& list, std::vector<std::string>& meshes)
	{
		if (!list.is_array())
			return false;
		for (const auto& item : list) {
			if (!item.is_string())
				return false;
			auto mesh = Util::NormalizeMeshPath(item.get_ref<const std::string&>());
			if (!Util::IsValidMeshPath(mesh))
				return false;
			meshes.push_back(Util::ToForwardSlashes(std::move(mesh)));
		}
		return true;
	}

	const WindowTextureRule* FindTextureRule(const char* path)
	{
		if (!path || !*path)
			return nullptr;
		thread_local std::map<std::string, const WindowTextureRule*, std::less<>> cache;
		if (const auto cached = cache.find(path); cached != cache.end())
			return cached->second;
		const auto key = Util::ToForwardSlashes(Util::NormalizeTexturePath(path));
		auto it = windows.masks.find(key);
		constexpr std::string_view pbr = "textures/pbr/";
		if (it == windows.masks.end() && key.starts_with(pbr))
			it = windows.masks.find("textures/" + key.substr(pbr.size()));
		const auto* rule = it != windows.masks.end() ? &it->second : nullptr;
		cache.emplace(path, rule);
		return rule;
	}

	const WindowTextureRule* FindWindowTexture(RE::BSShaderMaterial* material, RE::NiSourceTexture*& diffuse, std::string* sourcePath = nullptr)
	{
		const char* path{};
		if (material->GetType() == RE::BSShaderMaterial::Type::kLighting) {
			auto lighting = static_cast<RE::BSLightingShaderMaterialBase*>(material);
			diffuse = lighting->diffuseTexture.get();
			path = lighting->textureSet ? lighting->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
		} else if (material->GetType() == RE::BSShaderMaterial::Type::kEffect) {
			auto effect = static_cast<RE::BSEffectShaderMaterial*>(material);
			diffuse = effect->sourceTexture.get();
			path = effect->sourceTexturePath.c_str();
		}
		for (const char* candidate : { diffuse ? diffuse->name.c_str() : nullptr, path }) {
			if (const auto* rule = FindTextureRule(candidate)) {
				if (sourcePath)
					*sourcePath = Util::ToForwardSlashes(Util::NormalizeTexturePath(candidate));
				return rule;
			}
		}
		return nullptr;
	}

	std::string MeshPath(RE::TESObjectREFR* ref)
	{
		auto* base = ref ? ref->GetBaseObject() : nullptr;
		auto* model = base ? base->As<RE::TESModel>() : nullptr;
		const char* path = model ? model->GetModel() : nullptr;
		if (!path || !*path)
			return {};
		return Util::ToForwardSlashes(Util::NormalizeMeshPath(path));
	}

	float WindowGlowMultiplier(const RE::BSRenderPass* pass)
	{
		const auto& sun = globals::features::interiorSun;
		if (!sun.loaded || sun.settings.WindowGlowMultiplier == 1.0f || !globals::game::tes || !globals::game::tes->interiorCell ||
			!pass || !ExternalEmittance::UsesOwnEmit(*pass) || !pass->shaderProperty->material || windows.masks.empty())
			return 1.0f;
		RE::NiSourceTexture* diffuse{};
		const auto* rule = FindWindowTexture(pass->shaderProperty->material, diffuse);
		if (!rule || ((rule->whitelist || !rule->blacklist.empty()) && !rule->Matches(MeshPath(pass->geometry->GetUserData()))))
			return 1.0f;
		return sun.settings.WindowGlowMultiplier;
	}

	struct BSLightingShaderProperty_SetupGeometry
	{
		static bool thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry)
		{
			ExternalEmittance::RecordOwnEmit(*property, geometry);
			return func(property, geometry);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			globals::state->permutationData.MaterialEmissiveMultiplier = WindowGlowMultiplier(pass);
			func(shader, pass, renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void CollectPanes(RE::TESObjectCELL* cell)
	{
		std::vector<Pane> panes;
		std::vector<InteriorSunOpenings::ShellShape> shell;
		float3 shellMin{ FLT_MAX }, shellMax{ -FLT_MAX };
		std::unordered_set<const RE::BSGeometry*> geometries;
		if (windows.cell != cell) {
			windows.references.clear();
			// A merge failure belongs to the cell whose shell caused it; give the next cell a fresh attempt.
			windows.detectionFailed = false;
		}
		cell->ForEachReference([&](RE::TESObjectREFR* ref) {
			auto root = ref->Get3D();
			if (!root || ref->IsDisabled())
				return RE::BSContainer::ForEachResult::kContinue;
			auto& reference = windows.references[ref->GetFormID()];
			reference.seen = true;
			if (reference.root.get() != root) {
				reference.root.reset(root);
				reference.panes.clear();
				reference.shell.clear();
				auto base = ref->GetBaseObject();
				reference.meshPath = MeshPath(ref);
				RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* geometry) {
					auto& data = geometry->GetGeometryRuntimeData();
					auto property = data.shaderProperty.get();
					if (!data.skinInstance && geometry->AsTriShape() && property && property->material &&
						data.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_UV)) {
						std::string path;
						RE::NiSourceTexture* diffuse{};
						const auto* rule = FindWindowTexture(property->material, diffuse, &path);
						if (rule && rule->Matches(reference.meshPath)) {
							auto* mask = rule->useDiffuseMask ? diffuse : rule->mask.get();
							if (mask)
								reference.panes.push_back({ RE::NiPointer<RE::BSGeometry>(geometry), RE::NiSourceTexturePtr(mask), std::move(path), rule->transmitOnly });
						}
					}
					if (base && base->Is(RE::FormType::Static, RE::FormType::StaticCollection) && !data.skinInstance &&
						geometry->AsTriShape() && property && property->material && property->material->GetType() == RE::BSShaderMaterial::Type::kLighting &&
						property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows) && geometry->worldBound.radius > 0 &&
						(!data.alphaProperty || !data.alphaProperty->GetAlphaBlending() || data.alphaProperty->GetAlphaTesting()))
						reference.shell.emplace_back(geometry);
					return RE::BSVisit::BSVisitControl::kContinue;
				});
			}
			for (const auto& geometry : reference.shell)
				if (geometry->GetGeometryRuntimeData().rendererData && !geometry->GetAppCulled()) {
					shell.push_back({ geometry, geometry->world });
					const auto& bound = geometry->worldBound;
					const float3 center{ bound.center.x, bound.center.y, bound.center.z };
					shellMin = float3::Min(shellMin, center - float3(bound.radius));
					shellMax = float3::Max(shellMax, center + float3(bound.radius));
				}
			for (const auto& pane : reference.panes)
				if (geometries.insert(pane.geometry.get()).second)
					panes.push_back(pane);
			return RE::BSContainer::ForEachResult::kContinue;
		});
		std::erase_if(windows.references, [](const auto& pair) { return !pair.second.seen; });
		for (auto& [id, reference] : windows.references)
			reference.seen = false;
		if (windows.cell != cell || geometries != windows.geometries) {
			windows.current = nullptr;
			windows.vrWorkingEntries.reset();
			logger::info("[Interior Sun] Cell {:08X}: {} mapped window shapes", cell->GetFormID(), panes.size());
		}
		windows.shellMin = shellMin;
		windows.shellMax = shellMax;
		windows.detector.SetShell(std::move(shell));
		windows.cell = cell;
		windows.panes = std::move(panes);
		windows.geometries = std::move(geometries);
		windows.nextScan = std::chrono::steady_clock::now() + kRescanInterval;
	}

	bool Pipeline::Initialize()
	{
		auto device = globals::d3d::device;
		bytecode = Util::CompileShaderBlob(kShader, {}, "vs_5_0", "PaneVS");
		if (!bytecode)
			return false;
		DX::ThrowIfFailed(device->CreateVertexShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, paneVS.put()));
		Util::SetResourceName(paneVS.get(), "InteriorSun::Pane VS");
		fullscreenVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(kShader, {}, "vs_5_0", "FullscreenVS")));
		const std::vector<std::pair<const char*, const char*>> paneDefines{
			{ "INTERIOR_WINDOW_PANE", "1" }, { "RENDER_SHADOWMAP", "1" }, { "TEXTURE", "1" }, { "ALPHA_TEST", "1" },
			{ "SHADOWFILTER", "0" }, { "SHADOWSPLITCOUNT", "3" }
		};
		panePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kUtilityShader, paneDefines, "ps_5_0")));
		initializePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kShader, {}, "ps_5_0", "InitializeDepthPS")));
		opaquePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kShader, {}, "ps_5_0", "OpaqueCasterPS")));
		if (!fullscreenVS || !panePS || !initializePS || !opaquePS)
			return false;
		Util::SetResourceName(fullscreenVS.get(), "InteriorSun::Fullscreen VS");
		Util::SetResourceName(panePS.get(), "InteriorSun::Pane PS");
		Util::SetResourceName(initializePS.get(), "InteriorSun::InitializeDepth PS");
		Util::SetResourceName(opaquePS.get(), "InteriorSun::OpaqueCaster PS");

		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		// Only the sun-facing side admits light into the room.
		rs.CullMode = D3D11_CULL_BACK;
		rs.DepthClipEnable = true;
		DX::ThrowIfFailed(device->CreateRasterizerState(&rs, raster.put()));
		Util::SetResourceName(raster.get(), "InteriorSun::WindowRaster");
		D3D11_BLEND_DESC blend{};
		auto& rt = blend.RenderTarget[0];
		rt.BlendEnable = true;
		rt.SrcBlend = rt.DestBlend = rt.SrcBlendAlpha = rt.DestBlendAlpha = D3D11_BLEND_ONE;
		rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_MAX;
		rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
		DX::ThrowIfFailed(device->CreateBlendState(&blend, furthestPane.put()));
		Util::SetResourceName(furthestPane.get(), "InteriorSun::FurthestPane");
		D3D11_DEPTH_STENCIL_DESC depth{};
		depth.DepthEnable = true;
		depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&depth, writeDepth.put()));
		Util::SetResourceName(writeDepth.get(), "InteriorSun::WriteWindowDepth");
		if (globals::game::isVR) {
			// A VR cascade can already contain casters: closing a texel must never reopen one.
			depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
			DX::ThrowIfFailed(device->CreateDepthStencilState(&depth, restrictDepth.put()));
			Util::SetResourceName(restrictDepth.get(), "InteriorSun::RestrictWindowDepth");
		}
		D3D11_SAMPLER_DESC sampling{};
		sampling.Filter = D3D11_FILTER_ANISOTROPIC;
		sampling.MaxAnisotropy = D3D11_MAX_MAXANISOTROPY;
		sampling.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampling.MaxLOD = D3D11_FLOAT32_MAX;
		for (UINT mode = 0; mode < samplers.size(); ++mode) {
			sampling.AddressU = (mode & 2) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
			sampling.AddressV = (mode & 1) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
			DX::ThrowIfFailed(device->CreateSamplerState(&sampling, samplers[mode].put()));
			Util::SetResourceName(samplers[mode].get(), "InteriorSun::WindowSampler %u", mode);
		}
		constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PaneConstants>(), "InteriorSun::PaneConstants");
		return true;
	}

	bool Pipeline::NativeCameraPaneReady()
	{
		shaders.Update([this](Util::AsyncShaderSet& a_set) {
			a_set.Add<ID3D11VertexShader>(nativeCameraPaneVS, kShader, { { "WINDOW_CASTER_CAMERA", "1" } }, "PaneVS");
		});
		return nativeCameraPaneVS != nullptr;
	}

	ID3D11InputLayout* Pipeline::Layout(UINT uvOffset)
	{
		auto [it, inserted] = layouts.try_emplace(uvOffset);
		if (inserted) {
			D3D11_INPUT_ELEMENT_DESC elements[]{
				{ "POSITION", 0, uvOffset < 16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 0, DXGI_FORMAT_R16G16_FLOAT, 0, uvOffset, D3D11_INPUT_PER_VERTEX_DATA, 0 }
			};
			DX::ThrowIfFailed(globals::d3d::device->CreateInputLayout(elements, ARRAYSIZE(elements), bytecode->GetBufferPointer(), bytecode->GetBufferSize(), it->second.put()));
			Util::SetResourceName(it->second.get(), "InteriorSun::WindowLayout");
		}
		return it->second.get();
	}

	ID3D11PixelShader* Pipeline::UtilityCaster(const RE::BSShader& shader, uint32_t descriptor, bool opaque)
	{
		auto [it, inserted] = utilityCasters[opaque].try_emplace(descriptor);
		if (inserted) {
			auto defines = SIE::ShaderCache::GetTechniqueDefines(shader, descriptor);
			defines.emplace_back("INTERIOR_WINDOW_CASTER", "1");
			it->second.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kUtilityShader, defines, "ps_5_0", opaque ? "ClipWindowCaster" : "main")));
		}
		return it->second.get();
	}

	// Frees the window entry maps once interior sun shadows have stopped drawing; SizeCascade recreates them.
	void ReleaseCascades()
	{
		if (std::exchange(windows.boundReceiverCascades, 0u)) {
			ID3D11ShaderResourceView* entries[kCascadeCount]{};
			BindReceivers(entries);
		}
		auto release = [](Cascade& cascade) {
			cascade.rtv = nullptr;
			cascade.srv = nullptr;
			cascade.width = cascade.height = 0;
			cascade.written = cascade.held = false;
		};
		for (auto& cascade : windows.cascades)
			release(cascade);
		release(windows.volumetricCasterEntry);
		release(windows.mergedEntry);
		windows.current = nullptr;
		windows.vrWorkingEntries.reset();
	}

	void SizeCascade(Cascade& cascade, UINT width, UINT height)
	{
		if (cascade.width == width && cascade.height == height && cascade.srv)
			return;
		auto device = globals::d3d::device;
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		winrt::com_ptr<ID3D11Texture2D> texture;
		DX::ThrowIfFailed(device->CreateTexture2D(&desc, nullptr, texture.put()));
		Util::SetResourceName(texture.get(), "InteriorSun::WindowEntry");
		Cascade sized;
		DX::ThrowIfFailed(device->CreateRenderTargetView(texture.get(), nullptr, sized.rtv.put()));
		DX::ThrowIfFailed(device->CreateShaderResourceView(texture.get(), nullptr, sized.srv.put()));
		Util::SetResourceName(sized.rtv.get(), "InteriorSun::WindowEntry RTV");
		Util::SetResourceName(sized.srv.get(), "InteriorSun::WindowEntry SRV");
		sized.width = width;
		sized.height = height;
		cascade = std::move(sized);
	}

	bool DrawPane(const Pane& pane, const RE::BSGraphics::ViewData& eye, const RE::NiPoint3& adjust)
	{
		auto geometry = pane.geometry.get();
		auto& data = geometry->GetGeometryRuntimeData();
		auto mesh = data.rendererData;
		auto source = pane.mask->rendererTexture;
		if (!mesh || !mesh->vertexBuffer || !mesh->indexBuffer || !source || !source->resourceView || !data.shaderProperty || !data.shaderProperty->material)
			return false;
		auto& pipeline = windows.pipeline;
		auto context = globals::d3d::context;
		const auto count = geometry->AsTriShape()->GetTrishapeRuntimeData().triangleCount * 3u;
		const auto uvOffset = data.vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
		const UINT stride = Util::VertexStrideFromDesc(std::bit_cast<uint64_t>(data.vertexDesc));
		if (!count || uvOffset < 8 || uvOffset + sizeof(uint32_t) > stride)
			return false;
		auto transform = geometry->world;
		transform.translate -= adjust;
		alignas(16) DirectX::XMFLOAT3X4 world;
		Util::StoreTransform3x4NoScale(world, transform);
		const float4x4 viewProj = eye.viewProjMat;
		PaneConstants cb{};
		DirectX::XMStoreFloat4x4(&cb.worldViewProj, DirectX::XMMatrixScaling(transform.scale, transform.scale, transform.scale) *
														DirectX::XMLoadFloat3x4(&world) * DirectX::XMLoadFloat4x4(&viewProj));
		auto material = data.shaderProperty->material;
		cb.uvTransform = float4{ material->texCoordScale[0].x, material->texCoordScale[0].y, material->texCoordOffset[0].x, material->texCoordOffset[0].y };
		cb.alphaReference = data.alphaProperty && data.alphaProperty->GetAlphaTesting() ? data.alphaProperty->alphaThreshold / 255.0f : 0.5f;
		cb.transmitOnly = pane.transmitOnly;
		pipeline.constants->Update(cb);
		context->IASetInputLayout(pipeline.Layout(uvOffset));
		auto vertices = Util::AsReal(mesh->vertexBuffer);
		const UINT offset = 0;
		context->IASetVertexBuffers(0, 1, &vertices, &stride, &offset);
		context->IASetIndexBuffer(Util::AsReal(mesh->indexBuffer), DXGI_FORMAT_R16_UINT, 0);
		auto mask = Util::AsReal(source->resourceView);
		const auto mode = material->GetType() == RE::BSShaderMaterial::Type::kEffect ?
		                      UINT(static_cast<RE::BSEffectShaderMaterial*>(material)->effectClampMode.get()) :
		                      UINT(static_cast<RE::BSLightingShaderMaterialBase*>(material)->textureClampMode);
		auto sampler = pipeline.samplers[mode & 3u].get();
		context->PSSetSamplers(0, 1, &sampler);
		context->PSSetShaderResources(0, 1, &mask);
		context->DrawIndexed(count, 0, 0);
		return true;
	}

	void UnbindCaster()
	{
		if (!windows.casterBound)
			return;
		auto context = globals::d3d::context;
		ID3D11ShaderResourceView* none{};
		context->PSSetShaderResources(kCasterSlot, 1, &none);
		winrt::com_ptr<ID3D11PixelShader> bound;
		context->PSGetShader(bound.put(), nullptr, nullptr);
		if (windows.overridePS && bound.get() == windows.overridePS)
			context->PSSetShader(windows.savedPS.get(), nullptr, 0);
		windows.overridePS = nullptr;
		windows.savedPS = nullptr;
		windows.casterBound = false;
	}

	bool IsCurrentTarget()
	{
		if (!windows.current)
			return false;
		auto matches = [](const auto& state) { return state.depthStencil == windows.target && state.depthStencilSlice == windows.slice; };
		return globals::game::isVR ? matches(globals::game::shadowState->GetVRRuntimeData()) : matches(globals::game::shadowState->GetRuntimeData());
	}

	void SetPassState(const D3D11_VIEWPORT& viewport)
	{
		auto context = globals::d3d::context;
		context->RSSetViewports(1, &viewport);
		context->RSSetState(windows.pipeline.raster.get());
		context->GSSetShader(nullptr, nullptr, 0);
		context->HSSetShader(nullptr, nullptr, 0);
		context->DSSetShader(nullptr, nullptr, 0);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	}

	void CloseDepth(const Cascade& entries, ID3D11DepthStencilView* dsv)
	{
		auto context = globals::d3d::context;
		auto& pipeline = windows.pipeline;
		context->OMSetRenderTargets(0, nullptr, dsv);
		context->OMSetDepthStencilState(globals::game::isVR ? pipeline.restrictDepth.get() : pipeline.writeDepth.get(), 0);
		context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
		context->IASetInputLayout(nullptr);
		context->VSSetShader(pipeline.fullscreenVS.get(), nullptr, 0);
		context->PSSetShader(pipeline.initializePS.get(), nullptr, 0);
		auto entry = entries.srv.get();
		context->PSSetShaderResources(0, 1, &entry);
		context->Draw(3, 0);
	}

	bool Rasterize(Cascade& cascade, const RE::BSGraphics::ViewData& eye, const RE::NiPoint3& adjust, ID3D11DepthStencilView* dsv, bool nativeCamera)
	{
		CS_GPU_PASS("InteriorSun::WindowShadow");
		auto context = globals::d3d::context;
		auto& pipeline = windows.pipeline;
		Util::FullscreenPassScope scope(context);
		D3D11_VIEWPORT viewport{ eye.viewPort[0] * cascade.width, (1.0f - eye.viewPort[2]) * cascade.height,
			(eye.viewPort[1] - eye.viewPort[0]) * cascade.width, (eye.viewPort[2] - eye.viewPort[3]) * cascade.height, 0.0f, 1.0f };
		if (nativeCamera) {
			UINT count = 1;
			context->RSGetViewports(&count, &viewport);
			if (count == 0)
				return false;
		}
		if (viewport.Width <= 0 || viewport.Height <= 0)
			return false;
		SetPassState(viewport);
		const float clear[4]{};
		context->ClearRenderTargetView(cascade.rtv.get(), clear);
		auto rtv = cascade.rtv.get();
		context->OMSetRenderTargets(1, &rtv, nullptr);
		context->OMSetBlendState(pipeline.furthestPane.get(), nullptr, UINT_MAX);
		context->VSSetShader(nativeCamera ? pipeline.nativeCameraPaneVS.get() : pipeline.paneVS.get(), nullptr, 0);
		context->PSSetShader(pipeline.panePS.get(), nullptr, 0);
		auto cb = pipeline.constants->CB();
		context->VSSetConstantBuffers(0, 1, &cb);
		const UINT alphaReferenceSlot = globals::game::isVR ? 13 : 11;
		context->PSSetConstantBuffers(alphaReferenceSlot, 1, &cb);
		bool drew = false;
		cascade.skippedCasters.clear();
		for (auto& pane : windows.panes) {
			if (!DrawPane(pane, eye, adjust))
				continue;
			drew = true;
			if (!pane.transmitOnly)
				cascade.skippedCasters.insert(pane.geometry.get());
		}
		// The volumetric pass intersects both depth maps, so only the main map should impose the pane's alpha.
		if (drew && dsv && !cascade.detectOpenings)
			CloseDepth(cascade, dsv);
		return drew || cascade.detectOpenings;
	}

	Cascade* VRWorkingEntry(UINT index, UINT target)
	{
		using Target = RE::RENDER_TARGET_DEPTHSTENCIL;
		if (target != Target::kSHADOWMAPS_ESRAM1 && target != Target::kSHADOWMAPS_ESRAM2)
			return nullptr;
		if (!windows.vrWorkingEntries)
			windows.vrWorkingEntries.emplace();
		return &(*windows.vrWorkingEntries)[index][target == Target::kSHADOWMAPS_ESRAM2];
	}

	Cascade* VRCopiedEntry(UINT index, const RE::BSShadowLight::ShadowmapDescriptorVR& descriptor)
	{
		// After the native swap, slot 1 is the source copied into the final cascade.
		return VRWorkingEntry(index, descriptor.vrRenderTarget[1]);
	}

	bool PrepareVRReceiverCascade(UINT index, const RE::BSShadowLight::ShadowmapDescriptorVR& descriptor, Cascade*& panes)
	{
		const auto target = descriptor.renderTarget;
		const auto slice = descriptor.shadowmapIndex;
		if (target != RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM)
			return false;
		auto& stencil = globals::game::renderer->GetDepthStencilData().depthStencils[target];
		if (!stencil.texture || !stencil.depthSRV || slice >= std::size(stencil.views) || !stencil.views[slice])
			return false;
		D3D11_TEXTURE2D_DESC desc;
		Util::AsReal(stencil.texture)->GetDesc(&desc);
		if (slice >= desc.ArraySize)
			return false;

		panes = windows.panes.empty() ? nullptr : VRCopiedEntry(index, descriptor);
		if (panes && (!panes->written || panes->width != desc.Width || panes->height != desc.Height))
			panes = nullptr;

		auto& cascade = windows.cascades[index];
		const bool detect = globals::features::interiorSun.settings.DetectOpenings && !windows.detectionFailed;
		if (detect)
			SizeCascade(cascade, desc.Width, desc.Height);
		cascade.openings.target = target;
		cascade.openings.slice = slice;
		cascade.detectOpenings = false;
		if (detect) {
			// Receivers transform absolute world positions to shadow UV and depth, not camera-relative clip space.
			const auto worldToUV = DirectX::XMLoadFloat4x4(Util::AsReal(&descriptor.lightTransform));
			auto columns = DirectX::XMMatrixTranspose(worldToUV);
			columns.r[3] = DirectX::g_XMIdentityR3;
			RE::BSGraphics::ViewData eye{};
			eye.viewProjMat = DirectX::XMMatrixTranspose(columns) * DirectX::XMMatrixScaling(2, -2, 1) * DirectX::XMMatrixTranslation(-1, 1, 0);
			eye.viewPort[1] = eye.viewPort[2] = 1;
			cascade.detectOpenings = windows.detector.Prepare(cascade.openings, target, slice, eye, {});
		}
		if (panes && !cascade.detectOpenings) {
			CS_GPU_PASS("InteriorSun::CloseWindowDepth");
			Util::FullscreenPassScope scope(globals::d3d::context);
			SetPassState({ 0, 0, float(desc.Width), float(desc.Height), 0, 1 });
			CloseDepth(*panes, Util::AsReal(stencil.views[slice]));
		}
		return cascade.detectOpenings || panes;
	}

	bool DrawCascade(UINT index, UINT target, UINT slice, const RE::BSGraphics::ViewData& eye, const RE::NiPoint3& adjust, Cascade* working = nullptr, Cascade* copied = nullptr)
	{
		auto& targets = globals::game::renderer->GetDepthStencilData().depthStencils;
		if (target >= UINT(Util::GetDepthStencilCount()) || slice >= std::size(targets[target].views) || !targets[target].texture)
			return false;
		winrt::com_ptr<ID3D11DepthStencilView> dsv;
		globals::d3d::context->OMGetRenderTargets(0, nullptr, dsv.put());
		if (!dsv || dsv.get() != Util::AsReal(targets[target].views[slice]))
			return false;
		D3D11_TEXTURE2D_DESC desc;
		Util::AsReal(targets[target].texture)->GetDesc(&desc);
		const bool auxiliary = target == RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM;
		if (auxiliary && windows.panes.empty())
			return false;
		auto& cascade = copied ? *copied : working ? *working :
		                               auxiliary   ? windows.volumetricCasterEntry :
		                                             windows.cascades[index];
		const auto& settings = globals::features::interiorSun.settings;
		if (copied) {
			if (!cascade.written || cascade.width != desc.Width || cascade.height != desc.Height)
				return false;
		} else {
			SizeCascade(cascade, desc.Width, desc.Height);
			if (working)
				cascade.written = cascade.held = false;
			const bool closesDepth = !globals::game::isVR && !auxiliary;
			cascade.detectOpenings = closesDepth && settings.DetectOpenings && !windows.detectionFailed &&
			                         windows.detector.Prepare(cascade.openings, target, slice, eye, adjust);
			if (windows.preview && !cascade.detectOpenings && !auxiliary) {
				cascade.openings.target = target;
				cascade.openings.slice = slice;
			}
			const bool written = windows.panes.empty() ? cascade.detectOpenings : Rasterize(cascade, eye, adjust, closesDepth ? dsv.get() : nullptr, working != nullptr);
			if (!written)
				return false;
		}
		windows.current = &cascade;
		windows.target = target;
		windows.slice = slice;
		cascade.written = true;
		return true;
	}

	bool IsVRMappedSunTarget(UINT target)
	{
		using Target = RE::RENDER_TARGET_DEPTHSTENCIL;
		return target == Target::kSHADOWMAPS_ESRAM || target == Target::kSHADOWMAPS_ESRAM1 || target == Target::kSHADOWMAPS_ESRAM2;
	}

	void BeginBoundVRCascade()
	{
		auto& state = globals::game::shadowState->GetVRRuntimeData();
		if (!IsVRMappedSunTarget(state.depthStencil))
			return;
		auto scene = globals::game::smState->shadowSceneNode[0];
		auto sun = scene ? scene->GetRuntimeData().sunShadowDirLight : nullptr;
		if (!sun)
			return;
		auto& descriptors = sun->GetVRRuntimeData().shadowmapDescriptors;
		const auto count = std::min({ sun->shadowMapCount, descriptors.size(), UINT(kCascadeCount) });
		for (UINT i = 0; i < count; ++i) {
			if (descriptors[i].shadowmapIndex == state.depthStencilSlice) {
				auto view = Util::GetCameraData(0);
				auto working = VRWorkingEntry(i, state.depthStencil);
				if (working) {
					view.viewProjMat = DirectX::XMMatrixIdentity();
					DrawCascade(i, state.depthStencil, state.depthStencilSlice, view, {}, working);
				} else {
					auto copied = VRCopiedEntry(i, descriptors[i]);
					DrawCascade(i, state.depthStencil, state.depthStencilSlice, view, Util::GetEyePosition(0), nullptr, copied);
				}
				return;
			}
		}
	}

	bool EnsureCasterEntry()
	{
		if (!windows.failed && IsCurrentTarget())
			return true;
		UnbindCaster();
		if (windows.failed || !globals::game::isVR)
			return false;
		windows.current = nullptr;
		try {
			BeginBoundVRCascade();
		} catch (const std::exception& e) {
			logger::error("[Interior Sun] Could not prepare bound VR window cascade: {}", e.what());
			windows.failed = true;
		}
		return windows.current != nullptr;
	}

	void BeginCamera(RE::NiCamera* camera)
	{
		UnbindCaster();
		windows.current = nullptr;
		auto scene = globals::game::smState->shadowSceneNode[0];
		auto sun = scene ? scene->GetRuntimeData().sunShadowDirLight : nullptr;
		if (!sun)
			return;
		if (globals::game::isVR) {
			if (windows.panes.empty())
				return;
			auto& descriptors = sun->GetVRRuntimeData().shadowmapDescriptors;
			for (UINT i = 0; i < std::min({ sun->shadowMapCount, descriptors.size(), UINT(kCascadeCount) }); ++i) {
				auto& descriptor = descriptors[i];
				for (UINT pass = 0; pass < std::size(descriptor.camera); ++pass) {
					if (descriptor.camera[pass].get() != camera)
						continue;
					// Shadow cameras are single-view: both caster passes fill view slot 0, not one slot per eye.
					constexpr UINT view = 0;
					const auto viewData = Util::GetCameraData(view);
					const auto posAdjust = Util::GetEyePosition(view);
					const auto draw = [&](UINT target) {
						return !IsVRMappedSunTarget(target) && DrawCascade(i, target, descriptor.shadowmapIndex, viewData, posAdjust);
					};
					if (draw(descriptor.renderTarget) || draw(descriptor.vrRenderTarget[pass]))
						return;
				}
			}
		} else {
			auto& descriptors = sun->GetRuntimeData().shadowmapDescriptors;
			auto& state = globals::game::shadowState->GetRuntimeData();
			for (UINT i = 0; i < std::min({ sun->shadowMapCount, descriptors.size(), UINT(kCascadeCount) }); ++i) {
				auto& descriptor = descriptors[i];
				if (descriptor.camera.get() == camera && DrawCascade(i, descriptor.renderTarget, descriptor.shadowmapIndex, state.cameraData.getEye(), state.posAdjust.getEye()))
					return;
			}
		}
	}
}

void InteriorSun::InstallWindowGlowHooks()
{
	stl::write_vfunc<0x27, BSLightingShaderProperty_SetupGeometry>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
}

static void LoadWindowTextureRules(const json& config, std::string_view fileName)
{
	size_t duplicates = 0;
	for (const auto& [source, value] : config.items()) {
		auto resolved = Util::NormalizeTexturePath(source);
		if (!Util::IsValidTexturePath(resolved))
			continue;
		auto key = Util::ToForwardSlashes(std::move(resolved));
		if (windows.masks.contains(key)) {
			++duplicates;
			logger::debug("[Interior Sun] Ignoring {} in {}: it already has a rule", source, fileName);
			continue;
		}
		auto original = std::filesystem::path(key);
		WindowTextureRule rule;
		const json* mask = &value;
		if (value.is_object()) {
			if ((value.contains("whitelist") && !ReadMeshList(value.at("whitelist"), rule.whitelist.emplace())) ||
				(value.contains("blacklist") && !ReadMeshList(value.at("blacklist"), rule.blacklist))) {
				logger::warn("[Interior Sun] Invalid mesh list for {} in {}", source, fileName);
				continue;
			}
			if (const auto it = value.find("transmitOnly"); it != value.end()) {
				if (!it->is_boolean()) {
					logger::warn("[Interior Sun] Invalid transmitOnly value for {} in {}", source, fileName);
					continue;
				}
				rule.transmitOnly = it->get<bool>();
			}
			mask = value.contains("mask") ? &value.at("mask") : nullptr;
		}
		if (!mask || mask->is_null()) {
			rule.useDiffuseMask = true;
			windows.masks.emplace(key, std::move(rule));
			continue;
		}
		if (!mask->is_string())
			continue;
		auto file = std::filesystem::path(mask->get<std::string>());
		if (!file.has_filename() || file != file.filename() || Util::FixFilePath(file.extension().string()) != ".dds") {
			logger::warn("[Interior Sun] Invalid sibling DDS mapping for {} in {}", source, fileName);
			continue;
		}
		auto replacement = (original.parent_path() / file).make_preferred().string();
		RE::NiPointer<RE::NiTexture> texture;
		if (RE::BSResourceNiBinaryStream(replacement).good())
			RE::BSShaderManager::GetTexture(replacement.c_str(), true, texture, false);
		if (!texture || texture->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get()) {
			logger::warn("[Interior Sun] Could not load window shadow texture {} for {} in {}", replacement, source, fileName);
		} else {
			rule.mask.reset(static_cast<RE::NiSourceTexture*>(texture.get()));
			rule.maskPath = std::move(replacement);
		}
		windows.masks.emplace(key, std::move(rule));
	}
	if (duplicates)
		logger::info("[Interior Sun] Ignored {} textures in {} that already have a rule", duplicates, fileName);
}

void InteriorSun::LoadWindowTextures()
{
	constexpr std::string_view context = "Interior Sun window textures";
	auto files = Util::FileHelpers::GetSortedFiles(Util::PathHelpers::GetCommunityShaderPath() / "InteriorSun", ".json", context);
	InteriorSunWindows::PutOriginalFirst(files);
	for (const auto& path : files) {
		if (const auto config = Util::FileHelpers::ReadJsonObject(path, context))
			LoadWindowTextureRules(*config, Util::PathToUtf8(path.filename()));
	}
	logger::info("[Interior Sun] Loaded {} window texture mappings", windows.masks.size());
}

void InteriorSun::OnShaderSourceChanged(const std::filesystem::path& path)
{
	if (SIE::ShaderCache::ShaderSourceDependsOn(kUtilityShader, path) || SIE::ShaderCache::ShaderSourceDependsOn(kShader, path))
		windowShadersChanged.store(true, std::memory_order_release);
}

void InteriorSun::ExtendOpeningDepth(RE::TESObjectCELL* cell, RE::BSShadowDirectionalLight& light)
{
	if (windows.cell != cell || windows.failed || windows.detectionFailed || windows.shellMin.x > windows.shellMax.x || !globals::game::player)
		return;
	const auto player = globals::game::player->GetPosition();
	auto extend = [&](auto& maps, auto&& cameras, UINT count) {
		RE::NiCamera* first = count ? cameras(maps[0])[0].get() : nullptr;
		if (!first)
			return;
		const auto& nearSplit = first->GetRuntimeData2().viewFrustum;
		const float receiverReach = (nearSplit.fFar - nearSplit.fNear) * 0.5f;
		for (UINT i = 0; i < count; ++i) {
			for (auto& pointer : cameras(maps[i])) {
				if (!pointer)
					continue;
				auto& camera = *pointer;
				auto& frustum = camera.GetRuntimeData2().viewFrustum;
				auto& depth = (globals::game::isVR ? camera.GetVRRuntimeData().worldToCam : camera.GetRuntimeData().worldToCam)[2];
				const float range = frustum.fFar - frustum.fNear;
				if (!frustum.bOrtho || !(range > 0))
					continue;
				// Looking up can push nearby receivers beyond the far plane, invalidating their roof openings.
				const float extent = InteriorSunDepth::Extent(depth, player, windows.shellMin, windows.shellMax, receiverReach / range);
				if (extent <= 1.0f)
					continue;
				InteriorSunDepth::Extend(frustum, depth, extent);
			}
		}
	};
	if (globals::game::isVR) {
		auto& maps = light.GetVRRuntimeData().shadowmapDescriptors;
		extend(maps, [](auto& map) -> auto& { return map.camera; }, UINT(std::min({ light.shadowMapCount, maps.size(), UINT(kCascadeCount) })));
	} else {
		auto& maps = light.GetRuntimeData().shadowmapDescriptors;
		extend(maps, [](auto& map) { return std::span(&map.camera, 1); }, UINT(std::min({ light.shadowMapCount, maps.size(), UINT(kCascadeCount) })));
	}
}

void InteriorSun::SetupResources()
{
	if (globals::game::isVR)
		windows.pipeline.NativeCameraPaneReady();
}

std::string InteriorSun::WindowMask(const std::string& path)
{
	auto source = path.substr(0, path.find('|'));
	const auto* rule = FindTextureRule(source.c_str());
	if (!rule || rule->whitelist)
		return {};
	return rule->useDiffuseMask ? std::move(source) : rule->maskPath;
}

void InteriorSun::PreShadowMaps()
{
	if (windowShadersChanged.load(std::memory_order_relaxed) && windowShadersChanged.exchange(false, std::memory_order_acquire))
		ClearShaderCache();
	renderThread = true;
	if (windows.boundReceiverCascades) {
		ID3D11ShaderResourceView* none[kCascadeCount]{};
		BindReceivers(none);
		windows.boundReceiverCascades = 0;
	}
	auto cell = globals::game::tes ? globals::game::tes->interiorCell : nullptr;
	if (IsInteriorWithSun(cell))
		ApplyInteriorShadowDistance();
	if (globals::features::dx12Control.ReplacesShadowMaps()) {
		suppressedCell.store(nullptr, std::memory_order_relaxed);
		return;
	}
	if (!IsInteriorWithSun(cell) || !globals::shaderCache->IsEnabled() || !globals::state->ShaderEnabled(RE::BSShader::Type::Utility)) {
		if (windows.cell)
			OnSceneTransitionReset(true);
		suppressedCell.store(nullptr, std::memory_order_relaxed);
		return;
	}
	const auto* data = cell->GetRuntimeData().loadedData;
	const bool ready = cell->IsAttached() && data && data->refsFullyLoaded;
	if (windows.masks.empty() && !settings.DetectOpenings) {
		if (windows.cell)
			OnSceneTransitionReset(true);
		suppressedCell.store(settings.ShouldSuppressSun(ready, false, false) ? cell : nullptr, std::memory_order_relaxed);
		return;
	}
	if (!ready)
		windows.scannedLoadedCell = false;
	const bool firstLoadedScan = ready && !windows.scannedLoadedCell;
	if (firstLoadedScan)
		windows.references.clear();
	if (windows.cell != cell || std::chrono::steady_clock::now() >= windows.nextScan || firstLoadedScan) {
		CollectPanes(cell);
		windows.scannedLoadedCell = ready;
	}
	if (settings.DetectOpenings)
		windows.detector.Configure(settings);
	const bool closedShell = settings.DetectOpenings && windows.panes.empty() && !windows.failed && !windows.detectionFailed && windows.detector.ConfirmedClosed();
	const bool suppress = settings.ShouldSuppressSun(windows.scannedLoadedCell, !windows.panes.empty(), closedShell);
	suppressedCell.store(suppress ? cell : nullptr, std::memory_order_relaxed);
	if (suppress || (windows.panes.empty() && !settings.DetectOpenings) || windows.failed)
		return;
	try {
		if (!windows.pipeline.constants && !windows.pipeline.Initialize()) {
			windows.failed = true;
			return;
		}
		if (globals::game::isVR && !windows.panes.empty() && !windows.pipeline.NativeCameraPaneReady())
			return;
		windows.shadowPhase = true;
		for (auto& cascade : windows.cascades)
			cascade.written = false;
	} catch (const std::exception& e) {
		logger::error("[Interior Sun] Could not initialize window shadows: {}", e.what());
		windows.failed = true;
	}
}

void InteriorSun::StartShadowCamera::thunk(RE::BSShaderAccumulator* accumulator, RE::NiCamera* camera)
{
	if (renderThread && windows.shadowPhase && !windows.failed && camera) {
		try {
			BeginCamera(camera);
		} catch (const std::exception& e) {
			logger::error("[Interior Sun] Could not draw window shadow map: {}", e.what());
			windows.failed = true;
		}
	}
	func(accumulator, camera);
}

void InteriorSun::OnDraw()
{
	if (!renderThread || !windows.shadowPhase || windows.panes.empty())
		return;
	if (!EnsureCasterEntry())
		return;
	auto context = globals::d3d::context;
	if (!windows.casterBound) {
		auto srv = windows.current->srv.get();
		context->PSSetShaderResources(kCasterSlot, 1, &srv);
		windows.casterBound = true;
	}
	winrt::com_ptr<ID3D11PixelShader> bound;
	context->PSGetShader(bound.put(), nullptr, nullptr);
	if (!windows.overridePS || bound.get() != windows.overridePS)
		windows.savedPS = bound;
	auto replacement = windows.pipeline.opaquePS.get();
	auto state = globals::state;
	if (state->currentShader && state->currentShader->shaderType.get() == RE::BSShader::Type::Utility)
		replacement = windows.pipeline.UtilityCaster(*state->currentShader, windows.savedPS ? state->modifiedPixelDescriptor : state->modifiedVertexDescriptor, !windows.savedPS);
	else if (windows.savedPS)
		replacement = windows.savedPS.get();
	if (!replacement) {
		windows.failed = true;
		UnbindCaster();
		return;
	}
	if (replacement != bound.get())
		context->PSSetShader(replacement, nullptr, 0);
	windows.overridePS = replacement;
}

bool InteriorSun::ShouldSkipRenderPass(const RE::BSRenderPass* pass)
{
	if (!renderThread || !windows.shadowPhase || windows.failed || windows.geometries.empty())
		return false;
	if (!IsCurrentTarget() && (!globals::game::isVR || !windows.geometries.contains(pass->geometry) || !EnsureCasterEntry()))
		return false;
	return windows.current->skippedCasters.contains(pass->geometry);
}

void InteriorSun::PostShadowMaps()
{
	auto* preview = windows.preview.get();
	for (size_t i = 0; i < kCascadeCount; ++i) {
		auto& cascade = windows.cascades[i];
		// A reused cascade's entries and preview stay valid with its depth, unless it was drawn while shaders were off.
		cascade.held = cascade.held && windows.shadowPhase && !cascade.written && ShadowCascadeCacheFix::IsReused(i) &&
		               cascade.drawCount == ShadowCascadeCacheFix::DrawCount(i);
		if (preview && !cascade.held)
			preview->cascades[i].drawn = false;
	}
	if (!windows.shadowPhase) {
		constexpr uint32_t kIdleReleaseFrames = 600;
		if (++windows.idleFrames == kIdleReleaseFrames)
			ReleaseCascades();
		return;
	}
	windows.idleFrames = 0;
	UnbindCaster();
	windows.current = nullptr;
	windows.shadowPhase = false;
	ID3D11ShaderResourceView* entries[kCascadeCount]{};
	auto scene = globals::game::isVR ? globals::game::smState->shadowSceneNode[0] : nullptr;
	auto sun = scene ? scene->GetRuntimeData().sunShadowDirLight : nullptr;
	for (UINT i = 0; i < kCascadeCount; ++i) {
		auto& cascade = windows.cascades[i];
		auto* panes = windows.panes.empty() ? nullptr : &cascade;
		if (globals::game::isVR) {
			cascade.written = false;
			if (!sun || i >= sun->shadowMapCount || i >= sun->GetVRRuntimeData().shadowmapDescriptors.size())
				continue;
			try {
				cascade.written = PrepareVRReceiverCascade(i, sun->GetVRRuntimeData().shadowmapDescriptors[i], panes);
			} catch (const std::exception& e) {
				logger::error("[Interior Sun] Could not prepare VR receiver cascade: {}", e.what());
				windows.failed = true;
				break;
			}
		}
		auto* receiver = &cascade;
		if (cascade.written) {
			if (cascade.detectOpenings) {
				try {
					const bool inPlace = panes == &cascade;
					auto& merged = inPlace ? windows.mergedEntry : cascade;
					if (inPlace)
						SizeCascade(merged, cascade.width, cascade.height);
					auto& pipeline = windows.pipeline;
					windows.detector.Draw(cascade.openings, panes ? panes->srv.get() : nullptr, merged.rtv.get(), merged.srv.get(),
						pipeline.fullscreenVS.get(), pipeline.raster.get(), pipeline.writeDepth.get(), pipeline.samplers, preview, i, windows.scannedLoadedCell);
					if (inPlace) {
						std::swap(cascade.srv, merged.srv);
						std::swap(cascade.rtv, merged.rtv);
					}
				} catch (const std::exception& e) {
					logger::error("[Interior Sun] Could not combine physical openings: {}", e.what());
					windows.detectionFailed = true;
					cascade.detectOpenings = false;
					if (!panes)
						continue;
					// Rasterize left the depth close to the detector, so close it with the authored panes alone.
					Util::FullscreenPassScope scope(globals::d3d::context);
					auto& pipeline = windows.pipeline;
					windows.detector.CloseShadowDepth(cascade.openings, panes->srv.get(), pipeline.fullscreenVS.get(), pipeline.raster.get(), pipeline.writeDepth.get());
				}
			}
			receiver = cascade.detectOpenings ? &cascade : panes;
			if (preview && !cascade.detectOpenings)
				preview->Draw(i, cascade.openings, receiver->srv.get(), windows.pipeline.fullscreenVS.get(), windows.pipeline.raster.get());
			cascade.held = true;
			cascade.drawCount = ShadowCascadeCacheFix::DrawCount(i);
		}
		if (cascade.held) {
			entries[i] = receiver->srv.get();
			++windows.boundReceiverCascades;
		}
	}
	BindReceivers(entries);
}

void InteriorSun::OnSceneTransitionReset(bool)
{
	suppressedCell.store(nullptr, std::memory_order_relaxed);
	windows.scannedLoadedCell = false;
	// The shadow maps still hold the previous cell, which a load that opens and closes between frames hides from the cache.
	for (auto& cascade : windows.cascades)
		cascade.held = false;
	ShadowCascadeCacheFix::Invalidate();
	windows.current = nullptr;
	windows.vrWorkingEntries.reset();
	windows.preview.reset();
	windows.cell = nullptr;
	windows.references.clear();
	windows.detector.SetShell({});
	windows.panes.clear();
	windows.geometries.clear();
}

void InteriorSun::ClearShaderCache()
{
	suppressedCell.store(nullptr, std::memory_order_relaxed);
	UnbindCaster();
	windows.pipeline = {};
	windows.current = nullptr;
	windows.vrWorkingEntries.reset();
	windows.detector = {};
	windows.preview.reset();
	windows.nextScan = {};
	windows.detectionFailed = false;
	windows.failed = false;
}

void InteriorSun::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	section.Hint(T(TKEY("shadow_map_legend"), "Gray shows shadow depth. Orange marks detected openings and open parts of mapped windows."));
	if (windows.boundReceiverCascades) {
		if (!windows.preview) {
			windows.preview = std::make_unique<InteriorSunOpenings::ShadowMapPreview>(kCascadeCount);
			// Previews need the depth from before openings close it, so reused cascades must be drawn again.
			ShadowCascadeCacheFix::Invalidate();
		}
		auto& preview = *windows.preview;
		preview.visibleThisFrame = true;
		const auto count = std::ranges::count(preview.cascades, true, &InteriorSunOpenings::ShadowMapPreview::Cascade::drawn);
		const float gap = 2.0f * ImGui::GetStyle().CellPadding.x;
		const float rowWidth = float(count) * preview.kPreviewSize + float(count - 1) * gap;
		if (count && ImGui::BeginTable("##ShadowMaps", int(count), ImGuiTableFlags_SizingStretchSame, { std::min(rowWidth, ImGui::GetContentRegionAvail().x), 0 })) {
			for (size_t i = 0; i < preview.cascades.size(); ++i) {
				const auto& cascade = preview.cascades[i];
				if (!cascade.drawn || !ImGui::TableNextColumn())
					continue;
				ImGui::Text(T(TKEY("shadow_cascade"), "Shadow Cascade %u"), unsigned(i));
				const float size = std::clamp(ImGui::GetContentRegionAvail().x, 1.0f, float(cascade.image->desc.Width));
				ImGui::Image(cascade.image->srv.get(), { size, size });
			}
			ImGui::EndTable();
		}
		if (count)
			return;
	}
	ImGui::TextDisabled("%s", T(TKEY("shadow_map_unavailable"), "Waiting for an interior sun shadow map."));
}

void InteriorSun::Reset()
{
	if (windows.preview && !std::exchange(windows.preview->visibleThisFrame, false))
		windows.preview.reset();
}

void InteriorSun::RegisterUxActions()
{
	FEATURE_QUERY("windowShadows", "Report matched window textures and meshes, whether the sun is suppressed for lack of openings, sun cascades drawn, physical opening detection, shadow distances, and active debug previews.", [](const Feature* feature, const json&) -> json {
		auto result = json::object();
		const auto self = static_cast<const InteriorSun*>(feature);
		result["configuredDistance"] = self->settings.InteriorShadowDistance;
		result["activeDistance"] = RE::BSShaderManager::GetShadowDistanceCurrent();
		result["sunlit"] = self->IsActiveInteriorSun();
		result["sunSuppressed"] = self->IsCurrentSunSuppressed();
		auto& paths = result["matchedTextures"] = json::object();
		for (const auto& pane : windows.panes)
			paths[pane.sourcePath] = paths.value(pane.sourcePath, 0u) + 1u;
		auto& meshes = result["matchedMeshes"] = json::object();
		for (const auto& [id, reference] : windows.references)
			for (const auto& pane : reference.panes) {
				auto& count = meshes[pane.sourcePath][reference.meshPath];
				count = count.is_null() ? 1u : count.get<unsigned>() + 1u;
			}
		result["mappings"] = windows.masks.size();
		result["panes"] = windows.panes.size();
		result["cascades"] = windows.boundReceiverCascades;
		result["openingCascades"] = windows.boundReceiverCascades ? std::ranges::count_if(windows.cascades, [](const Cascade& c) { return c.written && c.detectOpenings; }) : 0;
		result["failed"] = windows.failed;
		auto& displayed = result["previewCascades"] = json::array();
		result["previewAllocated"] = bool(windows.preview);
		if (windows.preview)
			for (size_t i = 0; i < windows.preview->cascades.size(); ++i)
				if (windows.preview->cascades[i].drawn)
					displayed.push_back(i);
		return result;
	});
}
