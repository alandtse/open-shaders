#pragma once

#include "Buffer.h"
#include "Features/Wind/Settings/WindSettings.h"
#include "Utils/LazyShader.h"

#include <array>
#include <cstddef>
#include <memory>

struct alignas(16) GrassWindSpringFieldData
{
	float2 fieldMinimum;
	float2 previousFieldMinimum;
	float fieldHeight;
	float frameTime;
	float responseRadians;
	float maximumTiltRadians;
	float sensitivity;
	float springFrequency;
	float springDamping;
	uint32_t initialize;
	uint32_t fieldAvailable;
	float fieldSize;
	uint32_t textureSize;
	float maxDistance;
};

STATIC_ASSERT_ALIGNAS_16(GrassWindSpringFieldData);
static_assert(sizeof(GrassWindSpringFieldData) == 64);

struct alignas(16) GrassWindSpringData
{
	std::array<GrassWindSpringFieldData, WindSettingsLimits::kGrassWindSpringQualityRangeCount> fields;
	uint32_t activeField;
	uint32_t transientFieldMask;
	float flutterFrequency;
	float transientFlutterStrength;
	float3 flutterAmplitudeResponse;
	float transientFlutterFrequency;
	float flutterGustInfluence;
	float flutterWaveScale;
	float transientResponseRadians;
	float transientFlutterHalfLife;
	float ambientRippleScale;
	float stormWave;
	float stormVariation;
	float stormPhase;
};

STATIC_ASSERT_ALIGNAS_16(GrassWindSpringData);
static_assert(sizeof(GrassWindSpringData) == 256);
static_assert(offsetof(GrassWindSpringData, transientFieldMask) == 196);
static_assert(offsetof(GrassWindSpringData, flutterAmplitudeResponse) == 208);
static_assert(offsetof(GrassWindSpringData, flutterGustInfluence) == 224);
static_assert(offsetof(GrassWindSpringData, transientResponseRadians) == 232);
static_assert(offsetof(GrassWindSpringData, transientFlutterHalfLife) == 236);
static_assert(offsetof(GrassWindSpringData, ambientRippleScale) == 240);
static_assert(offsetof(GrassWindSpringData, stormPhase) == 252);

struct GrassWindState
{
	using TexturePair = std::array<std::unique_ptr<Texture2D>, 2>;

	std::unique_ptr<ConstantBuffer> springConstantBuffer;
	std::array<TexturePair, WindSettingsLimits::kGrassWindSpringQualityRangeCount> springResponseTextures;
	std::array<TexturePair, WindSettingsLimits::kGrassWindSpringQualityRangeCount> springVelocityTextures;
	winrt::com_ptr<ID3D11SamplerState> springSampler;
	std::array<uint32_t, WindSettingsLimits::kGrassWindSpringQualityRangeCount> springTextureIndices{};
	std::array<uint32_t, WindSettingsLimits::kGrassWindSpringQualityRangeCount> springTextureSizes{};
	std::array<float, WindSettingsLimits::kGrassWindSpringQualityRangeCount> springWorldSizes{};
	std::array<float2, WindSettingsLimits::kGrassWindSpringQualityRangeCount> springFieldMinimum{};
	std::array<float2, WindSettingsLimits::kGrassWindSpringQualityRangeCount> previousSpringFieldMinimum{};
	std::array<bool, WindSettingsLimits::kGrassWindSpringQualityRangeCount> springInitialized{};
	std::array<bool, WindSettingsLimits::kGrassWindSpringQualityRangeCount> springFieldAvailable{};
	Util::LazyShader<ID3D11ComputeShader> springComputeShader;
	// Extra storm wave time: for the ambient wave (stormPhase, wrapped) and for the vanilla wave, now and last frame.
	double stormPhase = 0.0;
	double vanillaStormTime = 0.0;
	double previousVanillaStormTime = 0.0;
};
