#include "RealRain.h"

#include <DirectXTex.h>

#include "LightLimitFix.h"
#include "LightLimitFix/Common.h"
#include "Wind/Wind.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"
#include "Utils/PointLightFlags.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RealRain::Settings,
	Enable,
	MotionStretch,
	MotionTransparency,
	Layers,
	Gusts,
	Curtains,
	RainRate,
	RainVisibility,
	RainVisibilityFactor,
	RainContrast,
	DropDensity,
	ShellVisibility,
	ShellDensity,
	ShellQuality,
	WindGusts,
	WindSensitivity,
	WindResponseSeconds,
	CurtainAmount,
	CurtainStrength)

namespace
{
	constexpr auto kDefaultRaindropsPath = L"Data\\Shaders\\RealRain\\Raindrops.png";

	/** @brief Loads a raindrop normal map (RGB normal, A coverage) as a mipmapped BC7 texture named a_name. */
	RealRain::RaindropTexture LoadRaindropTexture(const std::filesystem::path& a_path, const char* a_name)
	{
		RealRain::RaindropTexture result;
		const auto fail = [&](std::string a_status) {
			logger::warn("[Real Rain] {}: {}", Util::PathHelpers::ToUtf8(a_path), a_status);
			result.status = std::move(a_status);
			return std::move(result);
		};

		// Most presets ship without enbraindrops.png, so a missing file is not worth a warning
		if (!std::filesystem::exists(a_path)) {
			logger::debug("[Real Rain] Raindrop texture not found: {}", Util::PathHelpers::ToUtf8(a_path));
			result.status = std::format("Texture not found: {}", a_path.filename().string());
			return result;
		}

		DirectX::ScratchImage image;
		HRESULT hr = DirectX::LoadFromWICFile(a_path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, image);
		if (FAILED(hr))
			return fail(std::format("Failed to load texture (invalid image, HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));

		// Fit the drop billboard to the texture's alpha coverage, which needs 8-bit RGBA texels
		DirectX::ScratchImage rgbaImage;
		const auto* source = image.GetImage(0, 0, 0);
		if (source->format != DXGI_FORMAT_R8G8B8A8_UNORM) {
			hr = DirectX::Convert(*source, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, rgbaImage);
			if (FAILED(hr))
				return fail(std::format("Failed to load texture (invalid image, HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));
			source = rgbaImage.GetImage(0, 0, 0);
		}
		result.footprint = RealRainTexture::GetFootprint({ source->pixels, source->slicePitch }, source->width, source->height, source->rowPitch);

		// D3D11 only creates BC7 textures whose top mip is a multiple of four
		if (const auto& size = image.GetMetadata(); size.width % 4 != 0 || size.height % 4 != 0) {
			DirectX::ScratchImage resized;
			hr = DirectX::Resize(image.GetImages(), image.GetImageCount(), size, (size.width + 3) & ~std::size_t{ 3 }, (size.height + 3) & ~std::size_t{ 3 },
				DirectX::TEX_FILTER_DEFAULT, resized);
			if (FAILED(hr))
				return fail(std::format("Failed to resize texture (HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));
			image = std::move(resized);
		}

		DirectX::ScratchImage mipImage;
		hr = DirectX::GenerateMipMaps(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DirectX::TEX_FILTER_DEFAULT, 0, mipImage);
		if (FAILED(hr))
			return fail(std::format("Failed to generate mipmaps (HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));

		DirectX::ScratchImage bc7Image;
		hr = DirectX::Compress(mipImage.GetImages(), mipImage.GetImageCount(), mipImage.GetMetadata(),
			DXGI_FORMAT_BC7_UNORM, DirectX::TEX_COMPRESS_BC7_QUICK, 1.0f, bc7Image);
		if (FAILED(hr))
			return fail(std::format("Failed to compress texture (HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));

		const auto& metadata = bc7Image.GetMetadata();
		winrt::com_ptr<ID3D11Texture2D> texture;
		hr = DirectX::CreateTexture(globals::d3d::device, bc7Image.GetImages(), bc7Image.GetImageCount(), metadata,
			reinterpret_cast<ID3D11Resource**>(texture.put()));
		if (FAILED(hr))
			return fail(std::format("Failed to create GPU texture (HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));
		Util::SetResourceName(texture.get(), a_name);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
			.Format = DXGI_FORMAT_BC7_UNORM,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = static_cast<UINT>(metadata.mipLevels) }
		};
		hr = globals::d3d::device->CreateShaderResourceView(texture.get(), &srvDesc, result.srv.put());
		if (FAILED(hr))
			return fail(std::format("Failed to create shader resource view (HRESULT 0x{:08X})", static_cast<uint32_t>(hr)));
		Util::SetResourceName(result.srv.get(), "%s SRV", a_name);

		logger::info("[Real Rain] Loaded raindrop texture: {} ({}x{}, BC7, {} mips)", Util::PathHelpers::ToUtf8(a_path), metadata.width, metadata.height, metadata.mipLevels);
		return result;
	}
}

#define I18N_KEY_PREFIX "feature.real_rain."

void RealRain::DrawSettings()
{
	if (!defaultRaindrops.status.empty())
		Util::Text::WrappedWarning("%s", defaultRaindrops.status.c_str());

	// A preset's [RAIN] keys replace Enable, Motion Stretch and Motion Transparency while it is active
	const auto* lockReason = Feature::FindSettingsLockReason(GetShortName());
	{
		const Util::LockedSection enbLock(lockReason != nullptr, lockReason);
		ImGui::Checkbox(T(TKEY("enable"), "Enable"), &settings.Enable);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_tooltip"), "Renders rain as refractive drops. With Dynamic Cubemaps on, they reflect its cubemap."));
		}
	}

	ImGui::SeparatorText(T(TKEY("section_rain"), "Rain"));
	ImGui::SliderFloat(T(TKEY("rain_rate"), "Rain Rate"), &settings.RainRate, kMinRainRate, kMaxRainRate, "%.1f mm/h", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_rate_tooltip"), "How hard it rains in the weather's ordinary rain: 1 mm/h is drizzle, 25 mm/h heavy rain, 50 mm/h and up a downpour.\nThe weather scales it by its precipitation density, so storms rain about twice as hard, and thunderstorms get bigger drops.\nSets the drop sizes and how many drops fall. Scene settings can give each weather its own rate."));
	}
	ImGui::SliderFloat(T(TKEY("wind_sensitivity"), "Wind Sensitivity"), &settings.WindSensitivity, kMinWindSensitivity, kMaxWindSensitivity, "x%.2f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("wind_sensitivity_tooltip"), "How far the wind drives the rain sideways, gusts included. Higher slants the rain more in the same wind."));
	}
	if (globals::features::wind.loaded) {
		ImGui::SliderFloat(T(TKEY("wind_response"), "Wind Response Time"), &settings.WindResponseSeconds, 0.0f, kMaxWindResponseSeconds, "%.2f s", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("wind_response_tooltip"), "How long the rain takes to follow a change in the wind, as raindrops have inertia.\n0 follows the wind instantly."));
		}
	}

	ImGui::SeparatorText(T(TKEY("section_drops"), "Drops"));
	{
		const Util::LockedSection enbLock(lockReason != nullptr, lockReason);
		ImGui::SliderFloat(T(TKEY("motion_stretch"), "Motion Stretch"), &settings.MotionStretch, kMinMotionStretch, kMaxMotionStretch, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("motion_stretch_tooltip"), "How long the exposure each drop streaks over is.\nLow values give round drops, higher values longer streaks."));
		}
		ImGui::SliderFloat(T(TKEY("motion_transparency"), "Motion Transparency"), &settings.MotionTransparency, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("motion_transparency_tooltip"), "Fades the drops; higher values make rain more transparent."));
		}
	}
	ImGui::SliderFloat(T(TKEY("rain_visibility"), "Rain Visibility"), &settings.RainVisibility, kMinVisibility, kMaxRainVisibility, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_visibility_tooltip"), "How visible each nearby drop is. 1 is physical: a drop covers so little of each pixel it crosses that it barely shows.\nDaylight needs more than night, since drops show far less against a lit backdrop: set it per time of day in Scene Manager."));
	}
	ImGui::SliderFloat(T(TKEY("rain_visibility_factor"), "Rain Visibility Factor"), &settings.RainVisibilityFactor, kMinRainVisibilityFactor, kMaxRainVisibilityFactor, "x%.2f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_visibility_factor_tooltip"), "Multiplies Rain Visibility at every time of day, keeping the balance between day and night."));
	}
	ImGui::SliderFloat(T(TKEY("rain_contrast"), "Rain Contrast"), &settings.RainContrast, kMinRainContrast, kMaxRainContrast, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rain_contrast_tooltip"), "Each drop shows the ground through its middle and the sky around its edge. Higher pushes the two apart,\nso drops show against a flat sky as faint dark streaks. 1 is physical."));
	}
	ImGui::SliderInt(T(TKEY("drop_density"), "Drop Density"), &settings.DropDensity, 1, kMaxDropDensity, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("drop_density_tooltip"), "How many times the game's nearby drops are drawn in heavy rain; lighter rain draws fewer.\n1 keeps the game's own drop count. Each extra copy costs a little GPU time."));
	}

	ImGui::SeparatorText(T(TKEY("section_gusts"), "Wind Gusts"));
	ImGui::Checkbox(T(TKEY("gusts"), "Enable Gusts"), &settings.Gusts);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("gusts_tooltip"), "Gusts gather the rain into sheets: when one passes, the rain bursts heavier and is driven sideways,\nthen eases into a lull before returning to normal. Storms gust hard, steady rain barely at all. Costs some GPU time."));
	}
	{
		const Util::DisableGuard disableGusts(!settings.Gusts);
		ImGui::SliderFloat(T(TKEY("wind_gusts"), "Gust Strength"), &settings.WindGusts, 0.0f, kMaxWindGusts, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("wind_gusts_tooltip"), "How strongly the gusts gather and drive the rain. The weather's wind scales it."));
		}
		const Util::DisableGuard disableUnsupported(!LayersSupported());
		ImGui::Checkbox(T(TKEY("curtains"), "Rain Curtains"), &settings.Curtains);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("curtains_tooltip"), "Curtains of rain that gusts sweep across the land in the distance, hanging from the clouds.\nOnly in thunderstorms' downpours."));
		}
		{
			const Util::DisableGuard disableCurtains(!settings.Curtains);
			ImGui::SliderFloat(T(TKEY("curtain_amount"), "Curtain Amount"), &settings.CurtainAmount, kMinCurtainAmount, kMaxCurtainAmount, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("curtain_amount_tooltip"), "How many of the gusts gather into curtains. 1 is the default, a few distinct curtains in view."));
			}
			ImGui::SliderFloat(T(TKEY("curtain_strength"), "Curtain Strength"), &settings.CurtainStrength, kMinCurtainStrength, kMaxCurtainStrength, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("curtain_strength_tooltip"), "How dense each curtain is: how many times the weather's rain gathers in its core.\nHigh values give solid, dark curtains."));
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("section_shells"), "Rain Shells"));
	if (!LayersSupported())
		ImGui::TextWrapped("%s", T(TKEY("layers_vr_unsupported"), "Rain shells and curtains are not supported in VR."));
	const Util::DisableGuard disableUnsupported(!LayersSupported());
	ImGui::Checkbox(T(TKEY("layers"), "Enable Shells (Intensive)"), &settings.Layers);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("layers_tooltip"), "Fills the air with the drops real rain holds, which the game's rain is far too sparse to show:\nfaint streaks nearby and a grey veil further out.\nCosts noticeable GPU time, most at high resolutions."));
	}
	{
		const Util::DisableGuard disableShells(!settings.Layers);
		ImGui::SliderFloat(T(TKEY("shell_visibility"), "Shell Visibility"), &settings.ShellVisibility, kMinVisibility, kMaxShellVisibility, "%.1f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("shell_visibility_tooltip"), "How visible each streak in the rain shells is. 1 is physical.\nLike Rain Visibility, it wants more by day than at night: set it per time of day in Scene Manager."));
		}
		ImGui::SliderFloat(T(TKEY("shell_density"), "Shell Density"), &settings.ShellDensity, kMinShellDensity, kMaxShellDensity, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("shell_density_tooltip"), "Share of real rain's drops the rain shells draw. Lower is sparser and less grainy."));
		}
		const char* qualityNames[]{ T(TKEY("shell_quality_low"), "Low"), T(TKEY("shell_quality_medium"), "Medium"), T(TKEY("shell_quality_high"), "High") };
		ImGui::Combo(T(TKEY("shell_quality"), "Shell Quality"), &settings.ShellQuality, qualityNames, static_cast<int>(std::size(qualityNames)));
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("shell_quality_tooltip"), "How many streaks the rain shells draw in each pixel before the rest blend into an even haze.\nLower is faster, with fewer distinct streaks and more haze."));
		}
	}
}

void RealRain::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	const WeatherRain weather = GetWeatherRain();
	const PerFrame& data = perFrameCache;
	const auto metresPerSecond = [](float a_x, float a_y) { return std::hypot(a_x, a_y) * Util::Units::GAME_UNIT_TO_M; };
	ImGui::Text(T(TKEY("debug_weather_density"), "Weather precipitation density: %.2f"), weather.density);
	ImGui::Text(T(TKEY("debug_storminess"), "Storminess: %.2f"), weather.storm);
	ImGui::Text(T(TKEY("debug_weather_wind"), "Weather wind: %.2f"), weather.wind);
	ImGui::Text(T(TKEY("debug_gust_strength"), "Gust strength: %.2f"), data.Gust.w);
	ImGui::Text(T(TKEY("debug_wind_direction"), "Wind direction: %.0f deg"), DirectX::XMConvertToDegrees(std::atan2(data.Wind.y, data.Wind.x)));
	ImGui::Text(T(TKEY("debug_wind_speed"), "Wind speed: %.1f m/s"), data.Wind.z);
	ImGui::Text(T(TKEY("debug_camera_gust"), "Gust at camera: %.2f"), data.Wind.w);
	ImGui::Text(T(TKEY("debug_engine_drift"), "Engine rain drift: %.1f m/s"), metresPerSecond(data.DropVelocity.x, data.DropVelocity.y));
	ImGui::Text(T(TKEY("debug_gust_push"), "Added drift: %.1f m/s"), metresPerSecond(data.GustPush.z, data.GustPush.w));
	ImGui::Text(T(TKEY("debug_camera_speed"), "Camera speed the shells see: %.1f m/s"), metresPerSecond(data.CameraVelocity.x, data.CameraVelocity.y));
	ImGui::Text(T(TKEY("debug_rain_rate"), "Rain rate: %.1f mm/h"), data.RainRate);
	ImGui::Text(T(TKEY("debug_rain_visibility"), "Rain visibility: %.1f"), data.RainVisibility);
}

#undef I18N_KEY_PREFIX

void RealRain::LoadSettings(json& o_json)
{
	settings = o_json;
	// Out-of-range values are clamped; malformed ones (NaN included) fall back to the default
	const Settings defaults{};
	const auto clampOr = [](float a_value, float a_min, float a_max, float a_default) {
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	};
	settings.MotionStretch = clampOr(settings.MotionStretch, kMinMotionStretch, kMaxMotionStretch, defaults.MotionStretch);
	settings.MotionTransparency = clampOr(settings.MotionTransparency, 0.0f, 1.0f, defaults.MotionTransparency);
	settings.RainRate = clampOr(settings.RainRate, kMinRainRate, kMaxRainRate, defaults.RainRate);
	settings.RainVisibility = clampOr(settings.RainVisibility, kMinVisibility, kMaxRainVisibility, defaults.RainVisibility);
	settings.ShellVisibility = clampOr(settings.ShellVisibility, kMinVisibility, kMaxShellVisibility, defaults.ShellVisibility);
	settings.CurtainAmount = clampOr(settings.CurtainAmount, kMinCurtainAmount, kMaxCurtainAmount, defaults.CurtainAmount);
	settings.CurtainStrength = clampOr(settings.CurtainStrength, kMinCurtainStrength, kMaxCurtainStrength, defaults.CurtainStrength);
	settings.ShellDensity = clampOr(settings.ShellDensity, kMinShellDensity, kMaxShellDensity, defaults.ShellDensity);
	settings.RainVisibilityFactor = clampOr(settings.RainVisibilityFactor, kMinRainVisibilityFactor, kMaxRainVisibilityFactor, defaults.RainVisibilityFactor);
	settings.RainContrast = clampOr(settings.RainContrast, kMinRainContrast, kMaxRainContrast, defaults.RainContrast);
	settings.DropDensity = std::clamp(settings.DropDensity, 1, kMaxDropDensity);
	settings.ShellQuality = std::clamp(settings.ShellQuality, 0, 2);
	settings.WindGusts = clampOr(settings.WindGusts, 0.0f, kMaxWindGusts, defaults.WindGusts);
	settings.WindSensitivity = clampOr(settings.WindSensitivity, kMinWindSensitivity, kMaxWindSensitivity, defaults.WindSensitivity);
	settings.WindResponseSeconds = clampOr(settings.WindResponseSeconds, 0.0f, kMaxWindResponseSeconds, defaults.WindResponseSeconds);
}

void RealRain::MigrateLegacySettings(json& a_config) const
{
	const auto found = a_config.find("Real Rain");
	if (found == a_config.end() || !found->is_object())
		return;
	auto& saved = *found;
	const auto number = [&](const char* a_key) {
		const auto entry = saved.find(a_key);
		return entry != saved.end() && entry->is_number() ? entry->get<float>() : 0.0f;
	};
	const auto dropDefault = [&](const char* a_key, float a_legacyDefault) {
		if (std::abs(number(a_key) - a_legacyDefault) < 1e-3f)
			saved.erase(a_key);
	};
	// Rain Refraction's defaults suit its own drops and would all but hide these; values the user changed carry over
	constexpr float kLegacyMotionStretch = 2.0f;
	constexpr float kLegacyMotionTransparency = 0.91f;
	const bool hasWindKeys = saved.contains("WindInfluence") || saved.contains("CurtainScale");
	const bool allDefaults = !saved.contains("RainRate") && std::abs(number("MotionStretch") - kLegacyMotionStretch) < 1e-3f &&
	                         std::abs(number("MotionTransparency") - kLegacyMotionTransparency) < 1e-3f;
	if (!hasWindKeys && !allDefaults)
		return;
	dropDefault("MotionStretch", kLegacyMotionStretch);
	dropDefault("MotionTransparency", kLegacyMotionTransparency);
	if (!hasWindKeys)
		return;

	// Rain Refraction pushed the rain with gusts by WindInfluence and gathered it into sheets by a 0-1 CurtainStrength:
	// both are the Gusts here. This CurtainStrength is another quantity, and CurtainScale has no counterpart
	const float influence = number("WindInfluence");
	const float sheets = number("CurtainStrength");
	saved.erase("WindInfluence");
	saved.erase("CurtainStrength");
	saved.erase("CurtainScale");
	if (influence > 0.0f)
		saved["WindSensitivity"] = std::clamp(influence, kMinWindSensitivity, kMaxWindSensitivity);
	if (sheets > 0.0f)
		saved["WindGusts"] = std::clamp(sheets, 0.0f, kMaxWindGusts);
	if (influence > 0.0f || sheets > 0.0f)
		saved["Gusts"] = true;
}

void RealRain::SaveSettings(json& o_json)
{
	o_json = settings;
}

void RealRain::RestoreDefaultSettings()
{
	settings = {};
}

void RealRain::SetupResources()
{
	defaultRaindrops = LoadRaindropTexture(kDefaultRaindropsPath, "RealRain::DefaultRaindrops");

	D3D11_BLEND_DESC blendDesc{};
	blendDesc.RenderTarget[0].BlendEnable = TRUE;
	blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
	blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	if (FAILED(globals::d3d::device->CreateBlendState(&blendDesc, alphaBlendState.put()))) {
		logger::error("[Real Rain] Failed to create alpha blend state, refractive rain disabled");
		return;
	}
	Util::SetResourceName(alphaBlendState.get(), "RealRain::AlphaBlendState");

	// The shells are seen from inside, so neither face may be culled
	D3D11_RASTERIZER_DESC rasterizerDesc{};
	rasterizerDesc.FillMode = D3D11_FILL_SOLID;
	rasterizerDesc.CullMode = D3D11_CULL_NONE;
	rasterizerDesc.DepthClipEnable = TRUE;
	if (FAILED(globals::d3d::device->CreateRasterizerState(&rasterizerDesc, layersRasterizerState.put()))) {
		logger::error("[Real Rain] Failed to create rain shell rasterizer state, rain shells disabled");
		return;
	}
	Util::SetResourceName(layersRasterizerState.get(), "RealRain::LayersRasterizerState");

	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	if (SUCCEEDED(globals::d3d::device->CreateSamplerState(&samplerDesc, curtainSampler.put())))
		Util::SetResourceName(curtainSampler.get(), "RealRain::CurtainSampler");
	else
		logger::warn("[Real Rain] Failed to create the curtain sampler, rain curtains disabled");

	D3D11_TEXTURE2D_DESC skyTableDesc{};
	skyTableDesc.Width = kSkyTableWidth;
	skyTableDesc.Height = kSkyTableHeight;
	skyTableDesc.MipLevels = 1;
	skyTableDesc.ArraySize = 1;
	skyTableDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	skyTableDesc.SampleDesc.Count = 1;
	skyTableDesc.Usage = D3D11_USAGE_DEFAULT;
	skyTableDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	try {
		skyTableTexture = std::make_unique<Texture2D>(skyTableDesc, "RealRain::DropSkyTable");
		skyTableTexture->CreateSRV(D3D11_SHADER_RESOURCE_VIEW_DESC{ .Format = skyTableDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
		skyTableTexture->CreateRTV(D3D11_RENDER_TARGET_VIEW_DESC{ .Format = skyTableDesc.Format, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } });
	} catch (const std::exception& e) {
		logger::warn("[Real Rain] Failed to create the drop sky table, rain shells and curtains disabled: {}", e.what());
		skyTableTexture = nullptr;
	}
}

void RealRain::LoadPresetRaindrops(const std::filesystem::path& a_presetPath)
{
	presetRaindrops = LoadRaindropTexture(a_presetPath / "enbraindrops.png", "RealRain::PresetRaindrops");
}

ID3D11ShaderResourceView* RealRain::GetRaindropSRV() const
{
	if (IsManagedByENB() && presetRaindrops.srv)
		return presetRaindrops.srv.get();
	return defaultRaindrops.srv.get();
}

namespace
{
	/** @brief One weather's rain; 0 density without rain. */
	RealRain::WeatherRain GetRainOf(RE::TESWeather* a_weather)
	{
		if (!a_weather || !a_weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy) || !a_weather->precipitationData)
			return {};
		const float density = a_weather->precipitationData->GetSettingValue(RE::BGSShaderParticleGeometryData::DataID::kParticleDensity).f;
		return {
			.density = std::isfinite(density) ? std::clamp(density, 0.0f, RealRain::kMaxWeatherDensity) : 1.0f,
			// Frequency 255 means no thunder or lightning
			.storm = static_cast<std::uint8_t>(a_weather->data.thunderLightningFrequency) != 255 ? 1.0f : 0.0f,
			.wind = a_weather->data.windSpeed / 255.0f
		};
	}
}

RealRain::WeatherRain RealRain::GetWeatherRain() const
{
	// No sky (interiors): settings apply unscaled
	const auto sky = globals::game::sky;
	if (!sky || !sky->currentWeather)
		return { .density = 1.0f };
	const WeatherRain current = GetRainOf(sky->currentWeather);
	const float share = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
	if (share >= 1.0f || !sky->lastWeather)
		return current;
	const WeatherRain previous = GetRainOf(sky->lastWeather);
	return { std::lerp(previous.density, current.density, share), std::lerp(previous.storm, current.storm, share), std::lerp(previous.wind, current.wind, share) };
}

std::optional<float2> RealRain::UpdateFieldWind()
{
	const auto& wind = globals::features::wind;
	float2 direction{};
	float speed = 0.0f;
	if (!wind.loaded || !wind.GetPublishedAmbientWind(direction, speed) || !std::isfinite(direction.x * speed) || !std::isfinite(direction.y * speed)) {
		hasFieldWind = false;
		return std::nullopt;
	}
	const float seconds = std::max(RE::BSTimer::GetSingleton()->delta, 0.0f);
	const float blend = hasFieldWind && settings.WindResponseSeconds > 0.0f ? 1.0f - std::exp(-seconds / settings.WindResponseSeconds) : 1.0f;
	fieldWind.x = std::lerp(fieldWind.x, direction.x * speed, blend);
	fieldWind.y = std::lerp(fieldWind.y, direction.y * speed, blend);
	hasFieldWind = true;
	return fieldWind;
}

RealRain::Wind RealRain::GetWind(float a_gustiness)
{
	const auto fieldVelocity = UpdateFieldWind();
	const auto sky = globals::game::sky;
	if (!sky)
		return {};
	// The field already turns and lulls in storms, so it takes the place of the swing. The mean stays the weather's
	// direction, or the sheets' headings and lean would turn with every shift
	if (fieldVelocity && std::isfinite(sky->windAngle)) {
		const float2 mean{ std::cos(sky->windAngle), std::sin(sky->windAngle) };
		const float speed = std::hypot(fieldVelocity->x, fieldVelocity->y);
		const float2 direction = speed > 1e-6f ? float2{ fieldVelocity->x / speed, fieldVelocity->y / speed } : mean;
		return { .direction = direction, .speed = speed * kWindSpeedScale, .mean = mean };
	}
	// Sky::windAngle: counter-clockwise from +X, the direction the engine moves precipitation. Sky::windSpeed: the
	// weather's 0-1 wind, blended through transitions. Storms swing the direction (StormSwing)
	const float veer = kStormVeer * std::min(a_gustiness, 1.0f);
	const float angle = sky->windAngle + veer * StormSwing(static_cast<float>(gustTime));
	const float speed = std::isfinite(sky->windSpeed) ? std::max(sky->windSpeed, 0.0f) * kWindSpeedScale : 0.0f;
	if (!std::isfinite(angle) || !std::isfinite(sky->windAngle))
		return { .speed = speed };
	return { .direction = { std::cos(angle), std::sin(angle) }, .speed = speed, .mean = { std::cos(sky->windAngle), std::sin(sky->windAngle) }, .veer = veer };
}

namespace
{
	// CPU copy of Raindrop.hlsli's gust field, read at the camera. Mirrors its Gust* constants, GustRandom, GustNoise and
	// GustSheets
	namespace GustField
	{
		constexpr float kCell = 300.0f;
		constexpr float kChance = 0.65f;
		constexpr float kLifetime = 60.0f;
		constexpr float kMinLength = 120.0f;
		constexpr float kMaxLength = 280.0f;
		constexpr float kThickness = 25.0f;
		constexpr float kSpread = 2.0f;
		constexpr float kBow = 0.08f;
		constexpr float kTipDepth = 0.3f;
		constexpr float kWake = 0.15f;
		constexpr float kWakeOffset = 2.0f;
		constexpr float kWakeLength = 3.0f;
		constexpr float kGathering = 3.5f;
		constexpr float kBendScale = 600.0f;
		constexpr float kBend = 80.0f;

		/** @brief Random::pcg3d. */
		std::array<std::uint32_t, 3> Pcg3d(std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
		{
			std::uint32_t x = a_x * 1664525u + 1013904223u, y = a_y * 1664525u + 1013904223u, z = a_z * 1664525u + 1013904223u;
			x += y * z;
			y += z * x;
			z += x * y;
			x ^= x >> 16u;
			y ^= y >> 16u;
			z ^= z >> 16u;
			x += y * z;
			y += z * x;
			z += x * y;
			return { x, y, z };
		}

		std::array<float, 3> Random(std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
		{
			const auto h = Pcg3d(a_x, a_y, a_z);
			return { (h[0] >> 8) / 16777216.0f, (h[1] >> 8) / 16777216.0f, (h[2] >> 8) / 16777216.0f };
		}

		/** @brief Two independent smooth noises in [-1, 1] from one hash per corner. Mirrors Raindrop::GustNoise2. */
		std::array<float, 2> Noise2(float a_x, float a_y, float a_z, std::uint32_t a_seed)
		{
			const float lx = std::floor(a_x), ly = std::floor(a_y), lz = std::floor(a_z);
			const auto fade = [](float f) { return f * f * (3.0f - 2.0f * f); };
			const float ux = fade(a_x - lx), uy = fade(a_y - ly), uz = fade(a_z - lz);
			std::array<float, 8> cornersX{}, cornersY{};
			for (std::uint32_t k = 0; k < 8; ++k) {
				const auto cx = static_cast<std::uint32_t>(static_cast<int>(lx) + static_cast<int>(k & 1));
				const auto cy = static_cast<std::uint32_t>(static_cast<int>(ly) + static_cast<int>((k >> 1) & 1));
				const auto cz = static_cast<std::uint32_t>(static_cast<int>(lz) + static_cast<int>((k >> 2) & 1));
				const auto h = Pcg3d(cx ^ a_seed, cy ^ a_seed, cz ^ a_seed);
				cornersX[k] = (h[0] >> 8) / 8388608.0f - 1.0f;
				cornersY[k] = (h[1] >> 8) / 8388608.0f - 1.0f;
			}
			const auto mix = [](float a, float b, float t) { return a + (b - a) * t; };
			const auto trilinear = [&](const std::array<float, 8>& c) {
				return mix(mix(mix(c[0], c[1], ux), mix(c[2], c[3], ux), uy), mix(mix(c[4], c[5], ux), mix(c[6], c[7], ux), uy), uz);
			};
			return { trilinear(cornersX), trilinear(cornersY) };
		}

		/** @brief Rain gathered by the sheets and removed by their wakes. Mirrors Raindrop::GustSheets. */
		std::array<float, 2> Sheets(float a_airX, float a_airY, const RealRain::Wind& a_wind, float a_time)
		{
			const int homeX = static_cast<int>(std::floor(a_airX / kCell)), homeY = static_cast<int>(std::floor(a_airY / kCell));
			std::array<float, 2> sheets{};
			for (int y = -1; y <= 1; ++y) {
				for (int x = -1; x <= 1; ++x) {
					const int squareX = homeX + x, squareY = homeY + y;
					const auto seedX = static_cast<std::uint32_t>(squareX), seedY = static_cast<std::uint32_t>(squareY);
					const float phase = Random(seedX, seedY, 0x51ED27u)[0];
					const float cycle = a_time / kLifetime + phase;
					const float life = cycle - std::floor(cycle);
					const auto cycleSeed = static_cast<std::uint32_t>(static_cast<int>(std::floor(cycle)));
					const auto draw = Random(seedX, seedY, cycleSeed);
					if (draw[2] >= kChance)
						continue;
					const auto shape = Random(seedX, seedY, cycleSeed ^ 0x68E31DA4u);
					const float turn = a_wind.veer * RealRain::StormSwing((std::floor(cycle) - phase) * kLifetime);
					const float alongX = a_wind.mean.x * std::cos(turn) - a_wind.mean.y * std::sin(turn);
					const float alongY = a_wind.mean.x * std::sin(turn) + a_wind.mean.y * std::cos(turn);
					const float acrossX = -alongY, acrossY = alongX;
					const float offsetX = a_airX - (static_cast<float>(squareX) + draw[0]) * kCell;
					const float offsetY = a_airY - (static_cast<float>(squareY) + draw[1]) * kCell;
					const float halfLength = kMinLength + (kMaxLength - kMinLength) * shape[0];
					const float side = (offsetX * acrossX + offsetY * acrossY) / halfLength;
					if (std::abs(side) >= 1.0f)
						continue;
					const float arc = std::clamp(1.0f - side * side, 0.0f, 1.0f);
					const float depth = offsetX * alongX + offsetY * alongY - kBow * halfLength * arc;
					const float sheetDepth = kThickness * (1.0f + kSpread * life) * (kTipDepth + (1.0f - kTipDepth) * arc);
					const float thickness = sheetDepth * (depth > 0.0f ? 0.6f : 1.6f);
					// Sheet and wake fade out before the edge of the 3x3 search
					const float reach = std::clamp((std::abs(depth) / kCell - 0.6f) / 0.4f, 0.0f, 1.0f);
					const float searchFade = 1.0f - reach * reach * (3.0f - 2.0f * reach);
					const float profile = std::exp(-depth * depth / (thickness * thickness)) * searchFade;
					const float wakeDistance = (depth + kWakeOffset * sheetDepth) / (kWakeLength * sheetDepth);
					const float wake = std::exp(-wakeDistance * wakeDistance) * searchFade;
					const float t = std::clamp((std::abs(side) - 0.5f) / 0.5f, 0.0f, 1.0f);
					const float ends = 1.0f - t * t * (3.0f - 2.0f * t);
					const float rise = std::clamp(life / 0.12f, 0.0f, 1.0f);
					const float fall = std::clamp((life - 0.3f) / 0.7f, 0.0f, 1.0f);
					const float envelope = rise * rise * (3.0f - 2.0f * rise) * (1.0f - fall * fall * (3.0f - 2.0f * fall)) / (1.0f + kSpread * life);
					const float weight = (0.5f + 0.5f * shape[1]) * envelope * ends;
					sheets[0] += weight * profile;
					sheets[1] += weight * wake;
				}
			}
			return sheets;
		}
	}
}

void RealRain::UpdateGusts(const Wind& a_wind, float a_gustiness)
{
	const float seconds = RE::BSTimer::GetSingleton()->delta;
	if (!std::isfinite(seconds) || seconds <= 0.0f)
		return;
	// Integrate the wind velocity, so existing sheets keep drifting with the air when the wind turns instead of swinging
	// about the world origin. Reset now and then to keep precision; that only moves where gusts form
	gustDrift[0] += a_wind.direction.x * a_wind.speed * seconds;
	gustDrift[1] += a_wind.direction.y * a_wind.speed * seconds;
	gustTime += seconds;
	if (std::abs(gustDrift[0]) > 1e5 || std::abs(gustDrift[1]) > 1e5 || gustTime > 1e5) {
		gustDrift[0] = gustDrift[1] = 0.0;
		gustTime = 0.0;
	}

	// The sheet over the camera, read as the shaders read it
	const float4& eye = GetRainCameraPosition();
	float airX = eye.x * Util::Units::GAME_UNIT_TO_M - static_cast<float>(gustDrift[0]);
	float airY = eye.y * Util::Units::GAME_UNIT_TO_M - static_cast<float>(gustDrift[1]);
	const float time = static_cast<float>(gustTime);
	const float bendZ = time / GustField::kLifetime * 0.5f;
	const auto [bendX, bendY] = GustField::Noise2(airX / GustField::kBendScale, airY / GustField::kBendScale, bendZ, 0x2C9277B5u);
	airX += GustField::kBend * bendX;
	airY += GustField::kBend * bendY;
	const auto [sheets, wake] = a_gustiness > 0.0f ? GustField::Sheets(airX, airY, a_wind, time) : std::array<float, 2>{};
	cameraGust = std::max(1.0f + a_gustiness * (sheets * GustField::kGathering - wake * GustField::kWake), 0.0f);
	if (!std::isfinite(cameraGust))
		cameraGust = 1.0f;

	// Push = what the engine's drift lacks of kWindDriftShare of the wind, plus the gust over the camera, both scaled by
	// Wind Sensitivity. Wraps over the rain volume, which the shaders' wrap hides
	const float engineDrift = dropVelocity.w > 0.0f ? std::sqrt(dropVelocity.x * dropVelocity.x + dropVelocity.y * dropVelocity.y) * Util::Units::GAME_UNIT_TO_M : 0.0f;
	const float steadyDrift = std::max(settings.WindSensitivity * kWindDriftShare * a_wind.speed - engineDrift, 0.0f);
	if (std::isfinite(sheets))
		pushedSheets += (std::min(sheets, 1.0f) - pushedSheets) * (1.0f - std::exp(-seconds / kGustPushResponse));
	const float sheetDrift = settings.WindSensitivity * kGustPushSpeed * a_gustiness * pushedSheets;
	const float push = std::isfinite(steadyDrift + sheetDrift) ? (steadyDrift + sheetDrift) / Util::Units::GAME_UNIT_TO_M : 0.0f;
	gustPushVelocity = float2{ a_wind.direction.x * push, a_wind.direction.y * push };
	if (rainCubeSize > 0.0f) {
		gustPush[0] = std::fmod(gustPush[0] + gustPushVelocity.x * seconds, static_cast<double>(rainCubeSize));
		gustPush[1] = std::fmod(gustPush[1] + gustPushVelocity.y * seconds, static_cast<double>(rainCubeSize));
	}
}

namespace
{
	/**
	 * @brief Fills the rain shells' drop size class statistics, which depend only on the rain rate and storminess.
	 * Mirrors Raindrop.hlsli's DiameterRate, InterceptDensity, MeanDiameter, SpeedScale, NumberDensity and CrossSection.
	 */
	void SetShellClasses(RealRain::PerFrame& a_data)
	{
		constexpr float kSteadySlope = 4.1f, kStormSlope = 3.0f, kSteadyIntercept = 8000.0f;
		constexpr float kMinimumDiameter = 0.5f, kMaximumDiameter = 5.0f, kReferenceDiameter = 0.92f;
		constexpr std::array<float, 4> kShellClassEdges{ 0.5f, 1.0f, 2.0f, 5.0f };  // Mirrors RainLayers::ClassEdges
		const float rainRate = std::max(a_data.RainRate, 0.1f);
		const float steady = kSteadySlope * std::pow(rainRate, -0.21f);
		const float l = std::lerp(kSteadySlope, kStormSlope, std::clamp(a_data.Storminess, 0.0f, 1.0f)) * std::pow(rainRate, -0.21f);
		const float count = kSteadyIntercept / steady * (std::exp(-steady * kMinimumDiameter) - std::exp(-steady * kMaximumDiameter));
		const float intercept = count * l / std::max(std::exp(-l * kMinimumDiameter) - std::exp(-l * kMaximumDiameter), 1e-6f);
		const auto terminalVelocity = [](float a_diameter) { return 9.65f - 10.3f * std::exp(-0.6f * a_diameter); };
		// Integral of D^2 exp(-l D) from a_diameter up, without its constant factor
		const auto areaAbove = [l](float a_diameter) { return std::exp(-l * a_diameter) * (a_diameter * a_diameter / l + 2.0f * a_diameter / (l * l) + 2.0f / (l * l * l)); };
		float total = 0.0f;
		for (size_t k = 0; k < std::size(a_data.ShellClasses); ++k) {
			const float minimum = kShellClassEdges[k], maximum = kShellClassEdges[k + 1];
			const float range = maximum - minimum;
			const float tail = std::exp(-l * range);
			const float meanDiameter = minimum + 1.0f / l - range * tail / (1.0f - tail);
			// Shaders round half to even
			const float speedScale = std::max(1.0f, std::nearbyint(terminalVelocity(meanDiameter) / terminalVelocity(kReferenceDiameter) * RealRain::kFallSpeedSteps)) / RealRain::kFallSpeedSteps;
			const float crossSection = intercept * 0.25f * std::numbers::pi_v<float> * (areaAbove(minimum) - areaAbove(maximum)) * 1e-6f;
			const float numberDensity = intercept / l * (std::exp(-l * minimum) - std::exp(-l * maximum));
			a_data.ShellClasses[k] = float4{ speedScale, crossSection, numberDensity, 1.0f - tail };
			total += crossSection;
		}
		a_data.ShellRain = float4{ l, total, 0.0f, 0.0f };
	}
}

RealRain::PerFrame RealRain::GetCommonBufferData()
{
	if (!perFrameCacheChecker.IsNewFrame())
		return perFrameCache;

	const auto preset = presetResolver ? presetResolver() : std::nullopt;
	presetManaged = preset.has_value();
	// Rate, visibility and density come from the settings in both modes (no preset counterpart). The weather's
	// precipitation density scales the rate, and thunder switches drop sizes to a thunderstorm's
	const WeatherRain weather = GetWeatherRain();
	// Gusts scale with the weather's wind. Without Gusts the rain still drifts with the steady wind, at no cost
	const float gustiness = !settings.Gusts ? 0.0f : settings.WindGusts * std::clamp((weather.wind - kCalmWind) / (kGustyWind - kCalmWind), 0.0f, 1.0f);
	const Wind wind = GetWind(gustiness);
	UpdateGusts(wind, gustiness);
	MeasureCameraVelocity();
	const bool enabled = (preset ? preset->Enable != 0 : settings.Enable) && GetRaindropSRV() && alphaBlendState;
	// The motion history and the light list feed only the drawn rain. Off, they're skipped, and start afresh when it
	// draws again
	if (enabled)
		UpdateMotionHistory();
	else
		motionHistoryReset = true;
	PerFrame data{
		.Enable = enabled,
		.MotionStretch = preset ? preset->MotionStretch : settings.MotionStretch,
		.MotionTransparency = preset ? preset->MotionTransparency : settings.MotionTransparency,
		.RainVisibility = settings.RainVisibility * settings.RainVisibilityFactor,
		.ShellVisibility = settings.ShellVisibility,
		.RainRate = std::clamp(settings.RainRate * weather.density, kMinRainRate, kMaxRainRate),
		.ShellDensity = settings.ShellDensity,
		.Storminess = weather.storm,
		.CurtainChance = kCurtainChance * settings.CurtainAmount,
		.Gust = float4{ static_cast<float>(gustDrift[0]), static_cast<float>(gustDrift[1]), static_cast<float>(gustTime), gustiness },
		.Wind = float4{ wind.direction.x, wind.direction.y, wind.speed, cameraGust },
		.GustPush = float4{ static_cast<float>(gustPush[0]), static_cast<float>(gustPush[1]), gustPushVelocity.x, gustPushVelocity.y },
		.WindSwing = float4{ wind.mean.x, wind.mean.y, wind.veer, 0.0f },
		.CameraVelocity = float4{ cameraVelocity.x, cameraVelocity.y, 0.0f, 0.0f },
		.MotionHistory = float4{ motionHistoryAge, kMotionHistoryRate, static_cast<float>(motionHistoryCount), 0.0f },
		.ShellOverlap = static_cast<float>(settings.ShellQuality + 1),
		.RainContrast = settings.RainContrast
	};

	const auto& footprint = IsManagedByENB() && presetRaindrops.srv ? presetRaindrops.footprint : defaultRaindrops.footprint;
	data.TextureBounds = float4{ footprint.uvBounds[0], footprint.uvBounds[1], footprint.uvBounds[2], footprint.uvBounds[3] };
	data.TextureRadiusScale = float2{ footprint.radiusScale[0], footprint.radiusScale[1] };
	data.DropVelocity = dropVelocity;
	data.FallPhase = static_cast<float>(fallPhase);
	// Curtains hang only from a thunderstorm's downpour; the weather blend fades them through transitions
	data.CurtainStrength = settings.CurtainStrength * weather.storm;
	SetShellClasses(data);
	SetSkyColors(data);
	if (enabled) {
		SelectRainLights(data, GetRainCameraPosition());
	} else {
		rainLights = {};
		rainLightCount = 0;
	}

	perFrameCache = data;
	return data;
}

namespace
{
	/** @brief Share of a cloud layer the weather shows, 0-1, blended through the transition. Needs a current weather. */
	float GetCloudLayerShare(const RE::Sky* a_sky, int a_layer)
	{
		const auto shown = [a_layer](const RE::TESWeather* a_weather) {
			return a_weather->cloudLayerDisabledBits & (1u << a_layer) ? 0.0f : 1.0f;
		};
		const float current = shown(a_sky->currentWeather);
		return a_sky->lastWeather ? std::lerp(shown(a_sky->lastWeather), current, std::clamp(a_sky->currentWeatherPct, 0.0f, 1.0f)) : current;
	}
}

void RealRain::SetSkyColors(PerFrame& a_data)
{
	a_data.SkyUpper = float4{};
	a_data.SkyHorizon = float4{};
	a_data.CloudColor = float4{};
	const auto* sky = globals::game::sky;
	if (!sky || sky->mode.get() != RE::Sky::Mode::kFull)
		return;
	const auto& upper = sky->skyColor[(uint)RE::TESWeather::ColorTypes::kSkyUpper];
	const auto& horizon = sky->skyColor[(uint)RE::TESWeather::ColorTypes::kHorizon];
	a_data.SkyUpper = float4{ upper.red, upper.green, upper.blue, 1.0f };
	a_data.SkyHorizon = float4{ horizon.red, horizon.green, horizon.blue, 0.0f };

	// The cloud layers the vanilla sky draws: colours averaged by layer opacity, and the sky share they cover together
	const auto* clouds = sky->clouds;
	if (!clouds || !sky->currentWeather)
		return;
	RE::NiColor sum{};
	float weight = 0.0f;
	float clear = 1.0f;
	const int layers = std::min<int>(clouds->numLayers, RE::Clouds::kTotalLayers);
	for (int i = 0; i < layers; ++i) {
		// Layers the weather disables are only hidden: they keep their geometry, colour and alpha
		const float alpha = std::clamp(clouds->alphas[i], 0.0f, 1.0f) * GetCloudLayerShare(sky, i);
		if (!clouds->clouds[i] || alpha <= 0.0f)
			continue;
		sum.red += clouds->colors[i].red * alpha;
		sum.green += clouds->colors[i].green * alpha;
		sum.blue += clouds->colors[i].blue * alpha;
		weight += alpha;
		clear *= 1.0f - alpha;
	}
	if (weight <= 0.0f)
		return;
	a_data.CloudColor = float4{ sum.red / weight, sum.green / weight, sum.blue / weight, 1.0f - clear };
}

void RealRain::SelectRainLights(PerFrame& a_data, const float4& a_eye)
{
	struct Candidate
	{
		const RE::NiLight* key;
		float rank;
		float4 position;
		float4 color;
		uint flags;
		uint slot;  ///< Its slot in rainLights, or kMaxRainLights when it holds none
	};
	std::vector<Candidate> candidates;

	const auto* smState = globals::game::smState;
	if (auto* shadowSceneNode = smState ? smState->shadowSceneNode[0] : nullptr) {
		// Engine data only, so the drops are lit with or without Light Limit Fix. Its extension data (inverse-square flag,
		// emitter size) overlays engine fields and is only read while it is loaded
		const bool lightLimitFix = globals::features::lightLimitFix.loaded;
		const auto consider = [&](const RE::NiPointer<RE::BSLight>& a_entry) {
			auto* bsLight = a_entry.get();
			auto* niLight = bsLight ? bsLight->light.get() : nullptr;
			if (!niLight || bsLight->ambientLight || niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				return;
			const bool shadowLight = bsLight->IsShadowLight();
			// Spotlights light a cone, which the drops' point falloff can't follow
			if (shadowLight && static_cast<RE::BSShadowLight*>(bsLight)->GetIsFrustumLight())
				return;

			// A shadow light's lodDimmer drops to zero past the shadow distance; the drops take it unshadowed at any distance
			float fade = niLight->GetLightRuntimeData().fade * (shadowLight ? 1.0f : bsLight->lodDimmer);
			float softening = kMinLightSoftening;
			const uint flags = lightLimitFix ? PointLightFlags::GetRuntimeLightFlags(niLight) : 0u;
			if (flags & PointLightFlags::ToMask(PointLightFlags::Flags::Disabled))
				return;
			// Mirrors LightLimitFix::ProcessLight; 0.8 m^2 in game units mirrors LightLimitFix::ScaledUnitsSq
			if (bsLight->pointLight && (flags & PointLightFlags::ToMask(PointLightFlags::Flags::InverseSquare))) {
				const auto* ext = LLFCommon::RuntimeLightDataExt::Get(niLight);
				constexpr float scaledUnitsSq = 0.8f * 70.0f * 70.0f;
				fade *= 4.0f;
				softening = std::max(softening, scaledUnitsSq * ext->size * ext->size * 0.5f);
			}
			const auto& diffuse = niLight->GetLightRuntimeData().diffuse;
			float3 color{ diffuse.red, diffuse.green, diffuse.blue };
			Feature::ApplyPointLightColorOverrides(color);

			const auto& world = niLight->world.translate;
			const float3 offset{ world.x - a_eye.x, world.y - a_eye.y, world.z - a_eye.z };
			// Inverse-square irradiance at the camera: the drops it lights most are the ones nearest the eye
			const float rank = (color.x + color.y + color.z) * fade / (offset.x * offset.x + offset.y * offset.y + offset.z * offset.z + softening);
			if (rank > 1e-7f)
				candidates.push_back({ niLight, rank, float4{ world.x, world.y, world.z, softening }, float4{ color.x, color.y, color.z, fade }, flags, kMaxRainLights });
		};
		const auto& runtimeData = shadowSceneNode->GetRuntimeData();
		for (const auto& entry : runtimeData.activeLights)
			consider(entry);
		for (const auto& entry : runtimeData.activeShadowLights)
			consider(entry);
	}

	// Lights in the list rank higher, so they keep their place against near-equal ones
	for (auto& candidate : candidates) {
		for (uint i = 0; i < rainLightCount; ++i) {
			if (rainLights[i].key == candidate.key) {
				candidate.slot = i;
				candidate.rank *= kLightHysteresis;
				break;
			}
		}
	}
	const size_t wanted = std::min<size_t>(candidates.size(), kMaxRainLights);
	std::partial_sort(candidates.begin(), candidates.begin() + wanted, candidates.end(),
		[](const Candidate& a_left, const Candidate& a_right) { return a_left.rank > a_right.rank; });

	// Lights in the list follow the light while it's still lit, and fade in while wanted, out otherwise. One that
	// disappears fades out where it was last seen
	std::array<bool, kMaxRainLights> keep{};
	for (size_t i = 0; i < candidates.size(); ++i) {
		const auto& candidate = candidates[i];
		if (candidate.slot == kMaxRainLights)
			continue;
		rainLights[candidate.slot].position = candidate.position;
		rainLights[candidate.slot].color = candidate.color;
		rainLights[candidate.slot].flags = candidate.flags;
		keep[candidate.slot] = keep[candidate.slot] || i < wanted;
	}
	const float seconds = RE::BSTimer::GetSingleton()->realTimeDelta;
	const float step = std::isfinite(seconds) && seconds > 0.0f ? seconds / kLightFadeTime : 0.0f;
	uint held = 0;
	for (uint i = 0; i < rainLightCount; ++i) {
		RainLightSlot slot = rainLights[i];
		slot.weight = keep[i] ? std::min(slot.weight + step, 1.0f) : std::max(slot.weight - step, 0.0f);
		// A light that has faded out frees its slot
		if (keep[i] || slot.weight > 0.0f)
			rainLights[held++] = slot;
	}
	rainLightCount = held;
	// Wanted lights not in the list take the free slots, fading in from zero; with none free they wait for one
	for (size_t i = 0; i < wanted && rainLightCount < kMaxRainLights; ++i) {
		const auto& candidate = candidates[i];
		if (candidate.slot == kMaxRainLights)
			rainLights[rainLightCount++] = { candidate.key, std::min(step, 1.0f), candidate.position, candidate.color, candidate.flags };
	}

	a_data.LightCount = 0;
	for (uint i = 0; i < rainLightCount; ++i) {
		const auto& slot = rainLights[i];
		const float weight = slot.weight * slot.weight * (3.0f - 2.0f * slot.weight);
		if (weight <= 0.0f)
			continue;
		a_data.LightPosition[a_data.LightCount] = slot.position;
		a_data.LightColor[a_data.LightCount] = float4{ slot.color.x, slot.color.y, slot.color.z, slot.color.w * weight };
		a_data.LightFlags[a_data.LightCount] = slot.flags;
		++a_data.LightCount;
	}
}

bool RealRain::IsRefractiveRainPass()
{
	auto state = globals::state;
	// Runs per draw, so use the cached buffer instead of re-reading settings. Only while our rain shaders are bound:
	// with shader replacement off, or ours still compiling, the engine's own shaders draw the rain, and they ignore the
	// drop copies' offsets and the refractive blend
	return state->currentPixelDescriptor == static_cast<uint32_t>(SIE::ShaderCache::ParticleShaderTechniques::EnvCubeRain) &&
	       perFrameCache.Enable && state->customVertexShader && state->customPixelShader;
}

bool RealRain::HasRecentRainCamera() const
{
	return hasRainCameraPosition && globals::state->frameCount - rainCameraFrame <= 1u;
}

const float4& RealRain::GetRainCameraPosition() const
{
	return HasRecentRainCamera() ? rainCameraPosition : globals::game::frameBufferCached.GetCameraPosAdjust();
}

void RealRain::MeasureCameraVelocity()
{
	// Once per frame. The shells are camera-centred, so they need the drops' motion relative to the camera
	const float4& position = GetRainCameraPosition();
	const float seconds = RE::BSTimer::GetSingleton()->realTimeDelta;
	cameraStep = float2{};
	// The two sources can hold different cameras, so a switch between them starts the measurement afresh
	const bool fromRain = HasRecentRainCamera();
	if (fromRain != lastCameraFromRain)
		hasLastCameraPosition = false;
	lastCameraFromRain = fromRain;
	if (hasLastCameraPosition && seconds > 0.0f) {
		const float2 step{ (position.x - lastCameraPosition.x) / seconds, (position.y - lastCameraPosition.y) / seconds };
		const float speed = std::sqrt(step.x * step.x + step.y * step.y) * Util::Units::GAME_UNIT_TO_M;
		if (std::isfinite(speed) && speed <= kMaxCameraSpeed) {
			const float blend = 1.0f - std::exp(-seconds / kCameraVelocityResponse);
			cameraVelocity = float2{ std::lerp(cameraVelocity.x, step.x, blend), std::lerp(cameraVelocity.y, step.y, blend) };
			cameraStep = float2{ position.x - lastCameraPosition.x, position.y - lastCameraPosition.y };
		} else {
			// A teleport: the history from before it belongs to another place
			cameraVelocity = float2{};
			motionHistoryReset = true;
		}
	}
	lastCameraPosition = position;
	hasLastCameraPosition = std::isfinite(position.x) && std::isfinite(position.y);
}

void RealRain::UpdateMotionHistory()
{
	// The shells take each drop's path relative to the camera from this history: how far the drops moved against the
	// camera since each sample (UpdateDriftTable)
	const auto* timer = RE::BSTimer::GetSingleton();
	const float realSeconds = timer->realTimeDelta;
	const float gameSeconds = timer->delta;
	if (!std::isfinite(realSeconds) || realSeconds <= 0.0f || !std::isfinite(gameSeconds))
		return;
	// Engine drift per real second, gust push per game second, camera step per frame: all displacements this frame
	const float2 wind = dropVelocity.w > 0.0f ? float2{ dropVelocity.x * realSeconds, dropVelocity.y * realSeconds } : float2{};
	const float2 travel{ wind.x + gustPushVelocity.x * gameSeconds - cameraStep.x, wind.y + gustPushVelocity.y * gameSeconds - cameraStep.y };
	const double frameStart[2]{ motionTravel[0], motionTravel[1] };
	if (std::isfinite(travel.x) && std::isfinite(travel.y)) {
		motionTravel[0] += travel.x;
		motionTravel[1] += travel.y;
	}
	if (motionHistoryReset) {
		motionHistoryCount = 0;
		motionHistoryAge = 0.0f;
		motionHistoryReset = false;
	}
	motionHistoryAge += realSeconds;
	const float period = 1.0f / kMotionHistoryRate;
	for (UINT pushed = 0; motionHistoryAge >= period && pushed < kMotionHistorySize; ++pushed) {
		motionHistoryAge -= period;
		motionHistoryHead = (motionHistoryHead + 1) % kMotionHistorySize;
		// A long frame holds several samples: each takes the travel at its own time, motionHistoryAge before the frame's
		// end, with the travel taken as steady over the frame
		const double through = std::clamp(1.0 - static_cast<double>(motionHistoryAge) / realSeconds, 0.0, 1.0);
		motionHistory[motionHistoryHead] = { std::lerp(frameStart[0], motionTravel[0], through), std::lerp(frameStart[1], motionTravel[1], through) };
		motionHistoryCount = std::min(motionHistoryCount + 1, kMotionHistorySize);
	}
	motionHistoryAge = std::min(motionHistoryAge, period);

	motionHistoryUpload[0] = float2{};
	float2 oldest{};
	for (UINT k = 1; k <= kMotionHistorySize; ++k) {
		if (k <= motionHistoryCount) {
			const auto& sample = motionHistory[(motionHistoryHead + kMotionHistorySize - (k - 1)) % kMotionHistorySize];
			oldest = float2{ static_cast<float>(motionTravel[0] - sample[0]), static_cast<float>(motionTravel[1] - sample[1]) };
		}
		motionHistoryUpload[k] = oldest;
	}
}

namespace
{
	const RE::BSParticleShaderCubeEmitter* GetRainCubeEmitter(const RE::BSRenderPass* a_pass)
	{
		const auto* property = a_pass ? netimmerse_cast<RE::BSParticleShaderProperty*>(a_pass->shaderProperty) : nullptr;
		const auto* emitter = property ? property->particleEmitter : nullptr;
		static const std::uintptr_t rainVtable = RE::VTABLE_BSParticleShaderRainEmitter[0].address();
		if (!emitter || *reinterpret_cast<const std::uintptr_t*>(emitter) != rainVtable)
			return nullptr;
		return static_cast<const RE::BSParticleShaderCubeEmitter*>(emitter);
	}
}

void RealRain::MeasureDropVelocity(RE::BSRenderPass* a_pass)
{
	if (!dropVelocityChecker.IsNewFrame())
		return;
	// The per-frame buffer holds the world camera while the rain draws; elsewhere it may hold another camera, such as
	// the first-person arms camera
	rainCameraPosition = globals::game::frameBufferCached.GetCameraPosAdjust();
	hasRainCameraPosition = true;
	const uint32_t frame = globals::state->frameCount;
	rainCameraFrame = frame;
	const auto* cube = GetRainCubeEmitter(a_pass);
	if (!cube) {
		driftTracker.Reset();
		dropVelocity = float4{};
		return;
	}
	// Wind drift only. compositeOffsetVector also includes the camera offset that holds the rain still in the world,
	// which would count the player's movement as wind
	const RE::NiPoint3 offset = cube->offsetVector;
	const float cubeSize = std::max(cube->cubeSize, 1.0f);
	rainCubeSize = cubeSize;
	// Fall at terminal velocity, ignoring the weather's rain speed, over the game-time step, so rain slows with Slow
	// Time and kill cams. Sideways drift comes from the engine. Velocities are per real second, for a real shutter
	static const float referenceFallSpeed = (9.65f - 10.3f * std::exp(-0.6f * 0.92f)) / Util::Units::GAME_UNIT_TO_M;  // Mirrors Raindrop::TerminalVelocity(ReferenceDiameter)
	const auto* timer = RE::BSTimer::GetSingleton();
	const float seconds = timer->realTimeDelta;
	const float fall = -referenceFallSpeed * timer->delta;
	if (const auto step = driftTracker.Step(reinterpret_cast<std::uintptr_t>(cube), frame, offset.x, offset.y, cubeSize)) {
		const float3 travelled{ (*step)[0], (*step)[1], fall };
		// Wrapped over kFallSpeedSteps cubes, so every speed step's fall is a whole number of cubes at the wrap, which
		// the shader's cube wrap hides
		if (std::isfinite(travelled.z))
			fallPhase = std::fmod(fallPhase + travelled.z, static_cast<double>(kFallSpeedSteps) * cubeSize);
		const float3 measured{ travelled.x / seconds, travelled.y / seconds, travelled.z / seconds };
		if (seconds > 0.0f && std::isfinite(measured.x) && std::isfinite(measured.y) && std::isfinite(measured.z)) {
			// Smoothed, so a hitch doesn't flash every streak to a new length
			const float blend = dropVelocity.w > 0.0f ? 0.25f : 1.0f;
			dropVelocity = float4{ std::lerp(dropVelocity.x, measured.x, blend), std::lerp(dropVelocity.y, measured.y, blend),
				std::lerp(dropVelocity.z, measured.z, blend), 1.0f };
		}
	}
}

std::function<void()> RealRain::OnRenderPassBegin(const RE::BSRenderPass* a_pass)
{
	if (!a_pass || !a_pass->shader || a_pass->shader->shaderType.get() != RE::BSShader::Type::Particle ||
		a_pass->passEnum != kRainRenderPass || particlePass)
		return nullptr;
	[[maybe_unused]] static const bool registered = GpuPassCapabilities::Register("RealRain::Particles");
	particlePass.emplace("RealRain::Particles", GpuPassSpan::Spanning);
	return [this]() { particlePass.reset(); };
}

void RealRain::ModifyParticle(RE::BSRenderPass* a_pass)
{
	if (globals::state->currentPixelDescriptor != static_cast<uint32_t>(SIE::ShaderCache::ParticleShaderTechniques::EnvCubeRain))
		return;
	const auto* cube = GetRainCubeEmitter(a_pass);
	currentEngineZOffset = cube && std::isfinite(cube->offsetVector.z) ? cube->offsetVector.z : 0.0f;
	MeasureDropVelocity(a_pass);
	if (renderSpaceResetRequested.exchange(false)) {
		sceneColor.reset();
		drawCB = {};
		sceneFrame = UINT32_MAX;
		sceneCopyFailed = false;
		drawDataFailed = false;
	}

	// The rain vertex shader reads Enable even when refraction is off this frame
	auto context = globals::d3d::context;
	ID3D11Buffer* cbs[] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	context->VSSetConstantBuffers(5, 2, cbs);
	if (perFrameCache.Enable) {
		ID3D11ShaderResourceView* srv = GetRaindropSRV();
		context->PSSetShaderResources(kRaindropTextureSlot, 1, &srv);
		// The drops light themselves from Physical Sky; restored after the draw by RestoreParticleResources
		if (!particleResourcesBound) {
			BindRainResources(particleResources);
			particleResourcesBound = true;
		}
		CaptureSceneColor();
	}
	// The rain shaders read the draw data whether or not refraction is active this frame
	BindRenderSpace(Util::ConvertToDynamic(globals::state->screenSize), { 1, 1 }, false);
}

bool RealRain::CaptureSceneColor()
{
	if (sceneFrame == globals::state->frameCount)
		return true;
	if (sceneCopyFailed || drawDataFailed)
		return false;
	auto* source = Util::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN].texture);
	if (!source)
		return false;
	D3D11_TEXTURE2D_DESC desc{};
	source->GetDesc(&desc);
	if (desc.SampleDesc.Count != 1)
		return false;
	try {
		if (!sceneColor || sceneColor->desc.Width != desc.Width || sceneColor->desc.Height != desc.Height || sceneColor->desc.Format != desc.Format) {
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.CPUAccessFlags = 0;
			desc.MiscFlags = 0;
			auto next = std::make_unique<Texture2D>(desc, "RealRain::SceneColor");
			next->CreateSRV({ .Format = desc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MipLevels = 1 } });
			sceneColor = std::move(next);
		}
		CS_GPU_PASS("RealRain::CaptureScene");
		auto* context = globals::d3d::context;
		ID3D11ShaderResourceView* nullSRV = nullptr;
		context->PSSetShaderResources(kSceneColorSlot, 1, &nullSRV);
		const auto renderSize = Util::ConvertToDynamic(globals::state->screenSize);
		const D3D11_BOX region{ 0, 0, 0, std::min(desc.Width, static_cast<UINT>(std::round(renderSize.x))), std::min(desc.Height, static_cast<UINT>(std::round(renderSize.y))), 1 };
		context->CopySubresourceRegion(sceneColor->resource.get(), 0, 0, 0, 0, source, 0, &region);
		sceneFrame = globals::state->frameCount;
		return true;
	} catch (const std::exception& error) {
		logger::error("[Real Rain] Scene refraction unavailable: {}", error.what());
		sceneCopyFailed = true;
		return false;
	}
}

bool RealRain::BindRenderSpace(float2 a_rasterSize, float2 a_sourceScale, bool a_testDepth)
{
	renderSpace = DrawData{ .sourceScale = a_sourceScale, .rasterSize = a_rasterSize, .testDepth = a_testDepth, .engineZOffset = currentEngineZOffset };
	if (a_testDepth)
		sceneTargets.Save(globals::d3d::context);
	return BindDrawData(false);
}

bool RealRain::BindDrawData(bool a_dropCopy)
{
	auto* context = globals::d3d::context;
	ID3D11Buffer* cb = nullptr;
	ID3D11ShaderResourceView* srv = nullptr;
	if (!drawDataFailed) {
		try {
			DrawData next = renderSpace;
			next.sceneAvailable = sceneFrame == globals::state->frameCount;
			next.dropCopy = a_dropCopy;
			const size_t index = next.testDepth * 2u + next.dropCopy;
			auto& buffer = drawCB[index];
			const bool created = !buffer;
			if (created)
				buffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<DrawData>(), "RealRain::DrawData");
			if (created || std::memcmp(&next, &uploadedDrawData[index], sizeof(next)) != 0)
				buffer->Update(next);
			uploadedDrawData[index] = next;
			cb = buffer->CB();
			srv = next.sceneAvailable ? sceneColor->srv.get() : nullptr;
		} catch (const std::exception& error) {
			logger::error("[Real Rain] Rain draw data unavailable: {}", error.what());
			drawDataFailed = true;
		}
	}
	if (!drawDataBound) {
		context->VSGetConstantBuffers(kDrawDataSlot, 1, savedVertexDrawCB.put());
		context->PSGetConstantBuffers(kDrawDataSlot, 1, savedPixelDrawCB.put());
		drawDataBound = true;
	}
	context->VSSetConstantBuffers(kDrawDataSlot, 1, &cb);
	context->PSSetConstantBuffers(kDrawDataSlot, 1, &cb);
	context->PSSetShaderResources(kSceneColorSlot, 1, &srv);
	if (!cb)
		context->PSSetShaderResources(kSceneDepthSlot, 1, &srv);
	return cb != nullptr;
}

namespace
{
	/** @brief Drops per m^3 between 0.5 and 5 mm at a rain rate in mm/h, over N0. Mirrors Raindrop::NumberDensity. */
	float VisibleDropDensity(float a_rainRate)
	{
		const float rate = 4.1f * std::pow(a_rainRate, -0.21f);
		return (std::exp(-0.5f * rate) - std::exp(-5.0f * rate)) / rate;
	}
}

void RealRain::DrawDropCopies()
{
	// The engine draws the rain volume once per frame; its buffers, shaders and states are still bound
	if (!IsRefractiveRainPass() || !dropCopiesChecker.IsNewFrame())
		return;
	// DropDensity copies at kReferenceRainRate, scaled by rain rate, never fewer than the engine's own
	static const float referenceDensity = VisibleDropDensity(kReferenceRainRate);
	const float copies = static_cast<float>(settings.DropDensity) * VisibleDropDensity(perFrameCache.RainRate) / referenceDensity;
	const UINT copyCount = static_cast<UINT>(std::clamp(std::lround(copies), 1l, static_cast<long>(kMaxDropDensity)));
	if (copyCount <= 1)
		return;
	auto context = globals::d3d::context;

	winrt::com_ptr<ID3D11Buffer> indexBuffer;
	DXGI_FORMAT indexFormat{};
	UINT indexOffset = 0;
	context->IAGetIndexBuffer(indexBuffer.put(), &indexFormat, &indexOffset);
	winrt::com_ptr<ID3D11Buffer> vertexBuffer;
	UINT vertexStride = 0, vertexOffset = 0;
	context->IAGetVertexBuffers(0, 1, vertexBuffer.put(), &vertexStride, &vertexOffset);
	if (!indexBuffer || !vertexBuffer || !vertexStride)
		return;
	D3D11_BUFFER_DESC indexDesc{}, vertexDesc{};
	indexBuffer->GetDesc(&indexDesc);
	vertexBuffer->GetDesc(&vertexDesc);
	// A drop is four vertices and six indices; never index past the vertices
	const UINT indexSize = indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2;
	const UINT bufferIndices = indexDesc.ByteWidth > indexOffset ? (indexDesc.ByteWidth - indexOffset) / indexSize : 0;
	const UINT drops = vertexDesc.ByteWidth > vertexOffset ? (vertexDesc.ByteWidth - vertexOffset) / vertexStride / 4 : 0;
	const UINT indexCount = std::min(bufferIndices, drops * 6);
	if (!indexCount)
		return;

	CS_GPU_PASS("RealRain::DropCopies");
	// Every eye of every copy is an instance; the vertex shader takes the eye from the lowest bit, as the engine's draw does
	if (BindDrawData(true))
		context->DrawIndexedInstanced(indexCount, (copyCount - 1) * Util::EyeCount(), 0, 0, 0);
	BindDrawData(false);
}

void RealRain::ParticleShaderHacks()
{
	auto state = globals::state;
	if (!state->currentShader || state->currentShader->shaderType.get() != RE::BSShader::Type::Particle)
		return;
	if (!IsRefractiveRainPass())
		return;

	float blendFactor[4] = { 0, 0, 0, 0 };
	globals::d3d::context->OMSetBlendState(alphaBlendState.get(), blendFactor, 0xFFFFFFFF);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
}
