#include "VolumetricShadows.h"

#include "DX12/DX12Control.h"
#include "Globals.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"

#define I18N_KEY_PREFIX "feature.volumetric_shadows."

void VolumetricShadows::SetupResources()
{
	auto device = globals::d3d::device;

	// Create samplers
	{
		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &linearSampler));
		Util::SetResourceName(linearSampler, "VolumetricShadows::LinearSampler");
	}

	CompileComputeShaders();
}

void VolumetricShadows::CompileComputeShaders()
{
	downsampleShadowMip0CS.Get(L"Data\\Shaders\\VolumetricShadows\\DownsampleShadowCS.hlsl", { { "DOWNSAMPLE_SHADOW_MIP0", nullptr } }, "cs_5_0");
	downsampleShadowMip1CS.Get(L"Data\\Shaders\\VolumetricShadows\\DownsampleShadowCS.hlsl", { { "DOWNSAMPLE_SHADOW_MIP1", nullptr } }, "cs_5_0");
	blurShadowHorizontalCS.Get(L"Data\\Shaders\\VolumetricShadows\\BlurShadowCS.hlsl", { { "BLUR_HORIZONTAL", nullptr } }, "cs_5_0");
	blurShadowVerticalCS.Get(L"Data\\Shaders\\VolumetricShadows\\BlurShadowCS.hlsl", { { "BLUR_VERTICAL", nullptr } }, "cs_5_0");
}

void VolumetricShadows::ClearShaderCache()
{
	downsampleShadowMip0CS.Reset();
	downsampleShadowMip1CS.Reset();
	blurShadowHorizontalCS.Reset();
	blurShadowVerticalCS.Reset();

	CompileComputeShaders();
}

void VolumetricShadows::EarlyPrepass()
{
	CopyShadowLightData();
}

void VolumetricShadows::CopyShadowLightData()
{
	ZoneScoped;
	CS_GPU_PASS("VolumetricShadows::CopyShadowLightData");

	auto context = globals::d3d::context;

	{
		if (!globals::state->HasDirectionalShadows() || globals::features::dx12Control.ReplacesShadowMaps()) {
			SetSharedShadowMapSRV(context, nullptr);
			return;
		}

		auto* shadowView = globals::game::renderer->GetDepthStencilData()
		                       .depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM]
		                       .depthSRV;

		// Set once all four downsample/blur passes below actually dispatch --
		// gates whether shadowCopySRV (this pass's output) or the unfiltered
		// shadowView is published, so a skipped pass can't publish stale data.
		bool shadowCopyUpdated = false;

		// Downsample shadow texture array to fixed 512x512 (mip1: 256x256)
		if (shadowView) {
			constexpr uint32_t SHADOW_COPY_SIZE = 512;

			// Lazily create fixed-size output textures
			if (!shadowCopyTexture) {
				shadowCopyWidth = SHADOW_COPY_SIZE;
				shadowCopyHeight = SHADOW_COPY_SIZE;

				D3D11_TEXTURE2D_DESC copyDesc{};
				copyDesc.Width = SHADOW_COPY_SIZE;
				copyDesc.Height = SHADOW_COPY_SIZE;
				copyDesc.MipLevels = 2;
				copyDesc.ArraySize = 1;
				copyDesc.Format = DXGI_FORMAT_R16G16_UNORM;
				copyDesc.SampleDesc.Count = 1;
				copyDesc.SampleDesc.Quality = 0;
				copyDesc.Usage = D3D11_USAGE_DEFAULT;
				copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
				copyDesc.MiscFlags = 0;

				auto device = globals::d3d::device;
				DX::ThrowIfFailed(device->CreateTexture2D(&copyDesc, nullptr, &shadowCopyTexture));
				Util::SetResourceName(shadowCopyTexture, "VolumetricShadows::ShadowCopy");

				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = copyDesc.Format;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srvDesc.Texture2D.MostDetailedMip = 0;
				srvDesc.Texture2D.MipLevels = 2;
				DX::ThrowIfFailed(device->CreateShaderResourceView(shadowCopyTexture, &srvDesc, &shadowCopySRV));
				Util::SetResourceName(shadowCopySRV, "VolumetricShadows::ShadowCopy SRV");

				// Create mip-specific SRVs for blur passes
				srvDesc.Texture2D.MostDetailedMip = 0;
				srvDesc.Texture2D.MipLevels = 1;
				DX::ThrowIfFailed(device->CreateShaderResourceView(shadowCopyTexture, &srvDesc, &shadowCopyMip0SRV));
				Util::SetResourceName(shadowCopyMip0SRV, "VolumetricShadows::ShadowCopy SRV mip0");

				srvDesc.Texture2D.MostDetailedMip = 1;
				srvDesc.Texture2D.MipLevels = 1;
				DX::ThrowIfFailed(device->CreateShaderResourceView(shadowCopyTexture, &srvDesc, &shadowCopyMip1SRV));
				Util::SetResourceName(shadowCopyMip1SRV, "VolumetricShadows::ShadowCopy SRV mip1");

				D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = copyDesc.Format;
				uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				uavDesc.Texture2D.MipSlice = 0;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(shadowCopyTexture, &uavDesc, &shadowCopyMip0UAV));
				Util::SetResourceName(shadowCopyMip0UAV, "VolumetricShadows::ShadowCopy UAV mip0");

				uavDesc.Texture2D.MipSlice = 1;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(shadowCopyTexture, &uavDesc, &shadowCopyMip1UAV));
				Util::SetResourceName(shadowCopyMip1UAV, "VolumetricShadows::ShadowCopy UAV mip1");

				// Create temporary texture for blur intermediate result
				DX::ThrowIfFailed(device->CreateTexture2D(&copyDesc, nullptr, &shadowBlurTempTexture));
				Util::SetResourceName(shadowBlurTempTexture, "VolumetricShadows::ShadowBlurTemp");

				// Create mip-specific SRVs for blur temp texture
				srvDesc.Texture2D.MostDetailedMip = 0;
				srvDesc.Texture2D.MipLevels = 1;
				DX::ThrowIfFailed(device->CreateShaderResourceView(shadowBlurTempTexture, &srvDesc, &shadowBlurTempMip0SRV));
				Util::SetResourceName(shadowBlurTempMip0SRV, "VolumetricShadows::ShadowBlurTemp SRV mip0");

				srvDesc.Texture2D.MostDetailedMip = 1;
				srvDesc.Texture2D.MipLevels = 1;
				DX::ThrowIfFailed(device->CreateShaderResourceView(shadowBlurTempTexture, &srvDesc, &shadowBlurTempMip1SRV));
				Util::SetResourceName(shadowBlurTempMip1SRV, "VolumetricShadows::ShadowBlurTemp SRV mip1");

				uavDesc.Texture2D.MipSlice = 0;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(shadowBlurTempTexture, &uavDesc, &shadowBlurTempMip0UAV));
				Util::SetResourceName(shadowBlurTempMip0UAV, "VolumetricShadows::ShadowBlurTemp UAV mip0");

				uavDesc.Texture2D.MipSlice = 1;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(shadowBlurTempTexture, &uavDesc, &shadowBlurTempMip1UAV));
				Util::SetResourceName(shadowBlurTempMip1UAV, "VolumetricShadows::ShadowBlurTemp UAV mip1");
			}

			// Get input dimensions for dispatch sizing
			ID3D11Resource* shadowResource = nullptr;
			shadowView->GetResource(Util::AsW32(&shadowResource));

			if (shadowResource) {
				ID3D11Texture2D* shadowTexture = nullptr;
				shadowResource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&shadowTexture));

				auto* downsampleMip0 = downsampleShadowMip0CS.Get(L"Data\\Shaders\\VolumetricShadows\\DownsampleShadowCS.hlsl", { { "DOWNSAMPLE_SHADOW_MIP0", nullptr } }, "cs_5_0");
				auto* downsampleMip1 = downsampleShadowMip1CS.Get(L"Data\\Shaders\\VolumetricShadows\\DownsampleShadowCS.hlsl", { { "DOWNSAMPLE_SHADOW_MIP1", nullptr } }, "cs_5_0");
				auto* blurHorizontal = blurShadowHorizontalCS.Get(L"Data\\Shaders\\VolumetricShadows\\BlurShadowCS.hlsl", { { "BLUR_HORIZONTAL", nullptr } }, "cs_5_0");
				auto* blurVertical = blurShadowVerticalCS.Get(L"Data\\Shaders\\VolumetricShadows\\BlurShadowCS.hlsl", { { "BLUR_VERTICAL", nullptr } }, "cs_5_0");

				if (shadowTexture && !(downsampleMip0 && downsampleMip1 && blurHorizontal && blurVertical)) {
					const float lit[4] = { 1.0f, 1.0f, 0.0f, 0.0f };
					context->ClearUnorderedAccessViewFloat(shadowCopyMip0UAV, lit);
					context->ClearUnorderedAccessViewFloat(shadowCopyMip1UAV, lit);
					shadowCopyUpdated = true;
				}

				if (shadowTexture) {
					if (downsampleMip0 && downsampleMip1 && blurHorizontal && blurVertical) {
						D3D11_TEXTURE2D_DESC srcDesc;
						shadowTexture->GetDesc(&srcDesc);

						// Dispatch downsample compute shader
						auto renderer = globals::game::renderer;
						auto& esramDepthStencil = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM];

						// VR can leave this target without an SRV; a null t1 reads 0 and zeroes the min.
						auto* esramSRV = Util::AsReal(esramDepthStencil.depthSRV);
						ID3D11ShaderResourceView* csSrvs[2]{ Util::AsReal(shadowView), esramSRV ? esramSRV : Util::AsReal(shadowView) };
						context->CSSetShaderResources(0, 2, csSrvs);

						context->CSSetSamplers(0, 1, &linearSampler);

						// A group spans 16 source texels; a 32x reduction gathers twice per thread.
						auto dispatchSize = [&](uint32_t outputSize) {
							return srcDesc.Width / 16 / std::max(srcDesc.Width / outputSize / 16, 1u);
						};
						auto mip0Groups = dispatchSize(SHADOW_COPY_SIZE);
						auto mip1Groups = dispatchSize(SHADOW_COPY_SIZE / 2);

						// Mip 0 (cascade 1)
						ID3D11UnorderedAccessView* csUavs[1]{ shadowCopyMip0UAV };
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
						context->CSSetShader(downsampleMip0, nullptr, 0);
						{
							CS_GPU_PASS("VolumetricShadows::DownsampleMip0");
							context->Dispatch(mip0Groups, mip0Groups, 1);
						}

						// Mip 1 (cascade 0)
						csUavs[0] = shadowCopyMip1UAV;
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
						context->CSSetShader(downsampleMip1, nullptr, 0);
						{
							CS_GPU_PASS("VolumetricShadows::DownsampleMip1");
							context->Dispatch(mip1Groups, mip1Groups, 1);
						}

						// Unbind SRVs before blur passes
						csSrvs[0] = nullptr;
						csSrvs[1] = nullptr;
						context->CSSetShaderResources(0, 2, csSrvs);
						csUavs[0] = nullptr;
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);

						constexpr uint32_t mip0Size = SHADOW_COPY_SIZE;
						constexpr uint32_t mip1Size = SHADOW_COPY_SIZE / 2;

						// 11x11 separable blur for Mip 0
						{
							const uint32_t GROUP_SIZE = 128;

							// Horizontal pass: shadowCopy mip0 -> shadowBlurTemp mip0
							ID3D11ShaderResourceView* blurSrvs[1]{ shadowCopyMip0SRV };
							context->CSSetShaderResources(0, 1, blurSrvs);
							csUavs[0] = shadowBlurTempMip0UAV;
							context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
							context->CSSetShader(blurHorizontal, nullptr, 0);
							{
								CS_GPU_PASS("VolumetricShadows::BlurHMip0");
								context->Dispatch((mip0Size + GROUP_SIZE - 1) / GROUP_SIZE, mip0Size, 1);
							}

							// Unbind for next pass
							blurSrvs[0] = nullptr;
							context->CSSetShaderResources(0, 1, blurSrvs);
							csUavs[0] = nullptr;
							context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);

							// Vertical pass: shadowBlurTemp mip0 -> shadowCopy mip0
							blurSrvs[0] = shadowBlurTempMip0SRV;
							context->CSSetShaderResources(0, 1, blurSrvs);
							csUavs[0] = shadowCopyMip0UAV;
							context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
							context->CSSetShader(blurVertical, nullptr, 0);
							{
								CS_GPU_PASS("VolumetricShadows::BlurVMip0");
								context->Dispatch(mip0Size, (mip0Size + GROUP_SIZE - 1) / GROUP_SIZE, 1);
							}

							// Unbind
							blurSrvs[0] = nullptr;
							context->CSSetShaderResources(0, 1, blurSrvs);
							csUavs[0] = nullptr;
							context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
						}

						// 11x11 separable blur for Mip 1
						{
							const uint32_t GROUP_SIZE = 128;

							// Horizontal pass: shadowCopy mip1 -> shadowBlurTemp mip1
							ID3D11ShaderResourceView* blurSrvs[1]{ shadowCopyMip1SRV };
							context->CSSetShaderResources(0, 1, blurSrvs);
							csUavs[0] = shadowBlurTempMip1UAV;
							context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
							context->CSSetShader(blurHorizontal, nullptr, 0);
							{
								CS_GPU_PASS("VolumetricShadows::BlurHMip1");
								context->Dispatch((mip1Size + GROUP_SIZE - 1) / GROUP_SIZE, mip1Size, 1);
							}

							// Unbind for next pass
							blurSrvs[0] = nullptr;
							context->CSSetShaderResources(0, 1, blurSrvs);
							csUavs[0] = nullptr;
							context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);

							// Vertical pass: shadowBlurTemp mip1 -> shadowCopy mip1
							blurSrvs[0] = shadowBlurTempMip1SRV;
							context->CSSetShaderResources(0, 1, blurSrvs);
							csUavs[0] = shadowCopyMip1UAV;
							context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
							context->CSSetShader(blurVertical, nullptr, 0);
							{
								CS_GPU_PASS("VolumetricShadows::BlurVMip1");
								context->Dispatch(mip1Size, (mip1Size + GROUP_SIZE - 1) / GROUP_SIZE, 1);
							}

							// Unbind
							blurSrvs[0] = nullptr;
							context->CSSetShaderResources(0, 1, blurSrvs);
							csUavs[0] = nullptr;
							context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
						}

						// Cleanup CS state
						ID3D11SamplerState* nullSampler = nullptr;
						context->CSSetSamplers(0, 1, &nullSampler);
						context->CSSetShader(nullptr, nullptr, 0);

						shadowCopyUpdated = true;
					}
					shadowTexture->Release();
				}
				shadowResource->Release();
			}
		}

		auto* srv = shadowView ? (shadowCopyUpdated && shadowCopySRV ? shadowCopySRV : Util::AsReal(shadowView)) : nullptr;
		SetSharedShadowMapSRV(context, srv);
	}
}

namespace
{
	// Per-draw callers rebind at most once per frame per SRV: slot 18 is only written through
	// SetSharedShadowMapSRV, so a repeat bind in the same frame is redundant.
	ID3D11ShaderResourceView* boundSharedShadowSRV = nullptr;
	uint32_t boundSharedShadowFrame = UINT32_MAX;
	uint32_t directionalShadowsFrame = UINT32_MAX;
	bool directionalShadowsLatched = false;
}

void VolumetricShadows::SetSharedShadowMapSRV(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_srv)
{
	a_context->PSSetShaderResources(kSharedShadowMapShaderSlot, 1, &a_srv);
	boundSharedShadowSRV = a_srv;
	boundSharedShadowFrame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
}

void VolumetricShadows::SetShaderResources(ID3D11DeviceContext* a_context)
{
	const auto frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
	if (directionalShadowsFrame != frame) {
		directionalShadowsLatched = globals::state->HasDirectionalShadows() && !globals::features::dx12Control.ReplacesShadowMaps();
		directionalShadowsFrame = frame;
	}
	ID3D11ShaderResourceView* srv = directionalShadowsLatched ? shadowCopySRV : nullptr;
	if (srv == boundSharedShadowSRV && frame == boundSharedShadowFrame)
		return;
	SetSharedShadowMapSRV(a_context, srv);
}

void VolumetricShadows::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	static float debugRescale = .3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.f, 1.f);

	auto DisplayRT = [&](const char* label, ID3D11Texture2D* tex, ID3D11ShaderResourceView* srv, uint32_t mip) {
		if (srv && tex) {
			D3D11_TEXTURE2D_DESC desc;
			tex->GetDesc(&desc);
			const uint32_t width = std::max(desc.Width >> mip, 1u);
			const uint32_t height = std::max(desc.Height >> mip, 1u);
			char buf[128];
			snprintf(buf, sizeof(buf), "%s (%ux%u)", label, width, height);
			if (ImGui::TreeNode(buf)) {
				ImGui::Image(srv, { width * debugRescale, height * debugRescale });
				ImGui::TreePop();
			}
		}
	};

	// Mip 0 holds cascade 1, mip 1 holds cascade 0.
	DisplayRT(T(TKEY("buffer_cascade_0"), "VSM Cascade 0"), shadowCopyTexture, shadowCopyMip1SRV, 1);
	DisplayRT(T(TKEY("buffer_cascade_1"), "VSM Cascade 1"), shadowCopyTexture, shadowCopyMip0SRV, 0);
}

void VolumetricShadows::LoadSettings(json&)
{
	// No settings currently
}

void VolumetricShadows::SaveSettings(json&)
{
	// No settings currently
}

void VolumetricShadows::RestoreDefaultSettings()
{
	// No settings currently
}

struct CreateDepthStencil_VolumetricLighting
{
	static void thunk(RE::BSGraphics::Renderer* This, uint32_t a_target, RE::BSGraphics::DepthStencilTargetProperties* a_properties)
	{
		RE::BSGraphics::DepthStencilTargetProperties properties = *a_properties;
		a_properties->height = 1024;
		a_properties->width = 1024;
		func(This, a_target, &properties);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

void VolumetricShadows::PostPostLoad()
{
	stl::write_thunk_call<CreateDepthStencil_VolumetricLighting>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x9DC, 0x9DC, 0xC60));
}

bool VolumetricShadows::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}

#undef I18N_KEY_PREFIX
