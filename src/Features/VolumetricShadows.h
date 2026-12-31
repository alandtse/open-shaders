#pragma once

#include "Buffer.h"
#include "Utils/LazyShader.h"

/** @brief Provides downsampled VSM shadow maps for use by effects like particles and decals. */
struct VolumetricShadows : Feature
{
public:
	virtual inline std::string GetName() override { return "Volumetric Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.volumetric_shadows.name", "Volumetric Shadows"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "VolumetricShadows"; }
	virtual inline std::string_view GetShaderDefineName() override { return "VOLUMETRIC_SHADOWS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual bool IsCore() const override { return true; }
	virtual bool IsInMenu() const override { return true; }

	static constexpr uint32_t kSharedShadowMapShaderSlot = 18;

	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.volumetric_shadows.description", "Volumetric Shadows provides downsampled VSM shadow maps for use by effects like particles and decals.\nThis improves shadow quality on transparent objects with minimal performance impact."),
			{ T("feature.volumetric_shadows.key_feature_1", "Downsampled VSM shadows"),
				T("feature.volumetric_shadows.key_feature_2", "Gaussian blur filtering"),
				T("feature.volumetric_shadows.key_feature_3", "Multi-cascade support"),
				T("feature.volumetric_shadows.key_feature_4", "Optimized for effects rendering") } };
	};

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	// Compute shaders
	Util::LazyShader<ID3D11ComputeShader> downsampleShadowMip0CS;
	Util::LazyShader<ID3D11ComputeShader> downsampleShadowMip1CS;
	Util::LazyShader<ID3D11ComputeShader> blurShadowHorizontalCS;
	Util::LazyShader<ID3D11ComputeShader> blurShadowVerticalCS;

	// Downsampled shadow texture with 2 mip levels
	ID3D11Texture2D* shadowCopyTexture = nullptr;
	ID3D11ShaderResourceView* shadowCopySRV = nullptr;
	ID3D11ShaderResourceView* shadowCopyMip0SRV = nullptr;
	ID3D11ShaderResourceView* shadowCopyMip1SRV = nullptr;
	ID3D11UnorderedAccessView* shadowCopyMip0UAV = nullptr;
	ID3D11UnorderedAccessView* shadowCopyMip1UAV = nullptr;
	uint32_t shadowCopyWidth = 0;
	uint32_t shadowCopyHeight = 0;

	// Temporary texture for blur intermediate result
	ID3D11Texture2D* shadowBlurTempTexture = nullptr;
	ID3D11ShaderResourceView* shadowBlurTempMip0SRV = nullptr;
	ID3D11ShaderResourceView* shadowBlurTempMip1SRV = nullptr;
	ID3D11UnorderedAccessView* shadowBlurTempMip0UAV = nullptr;
	ID3D11UnorderedAccessView* shadowBlurTempMip1UAV = nullptr;

	// Samplers
	winrt::com_ptr<ID3D11SamplerState> linearSampler;

	/** @brief Draws the ImGui settings panel for volumetric shadows. */
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	/** @brief Creates GPU resources including samplers, compute shaders, and shadow textures. */
	virtual void SetupResources() override;
	/** @brief Releases and recompiles all compute shaders. */
	virtual void ClearShaderCache() override;
	/** @brief Compiles (or re-lazily-compiles) the downsample and blur compute shaders. */
	void CompileComputeShaders();
	/** @brief Builds the shared VSM copy after directional shadow maps are rendered. */
	virtual void EarlyPrepass() override;

	/** @brief Copies and downsamples the directional shadow map, then applies Gaussian blur filtering. */
	void CopyShadowLightData();
	/** @brief Binds the current shared shadow map for pixel shaders. */
	void SetShaderResources(ID3D11DeviceContext* a_context);

	/**
	 * @brief Binds the shared VSM shadow map for a draw that runs with isolated context state.
	 *
	 * Unlike SetShaderResources() this never consults the per-frame bind cache, whose recorded slot belongs to
	 * the caller's own context state.
	 */
	void BindShadowMap(ID3D11DeviceContext* a_context) const
	{
		ID3D11ShaderResourceView* shadowMap = shadowCopySRV;
		a_context->PSSetShaderResources(kSharedShadowMapShaderSlot, 1, &shadowMap);
		a_context->CSSetShaderResources(kSharedShadowMapShaderSlot, 1, &shadowMap);
	}

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	virtual bool SupportsVR() override { return true; }
	/** @brief Installs the engine hook for binding the shared shadow map SRV. */
	virtual void PostPostLoad() override;

private:
	static void SetSharedShadowMapSRV(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_srv);
};
