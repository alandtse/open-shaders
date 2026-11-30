#include "SnowDeformation.h"
#include "Utils/DebugSection.h"
#include "Utils/PrecipitationCapture.h"

#include "Features/Skylighting.h"
#include "Features/SnowCover.h"
#include "Features/TerrainBlending.h"
#include "Globals.h"
#include "GpuPass.h"
#include "ShaderCache.h"
#include "SnowDeformationMath.h"
#include "State.h"
#include "Utils/ActorUtils.h"
#include "Utils/BodyCapsules.h"
#include "Utils/D3D.h"
#include "Utils/DevBenchUx.h"
#include "Utils/Game.h"
#include "Utils/UI.h"
#include "Utils/VersionedRelocation.h"

#include "RE/B/bhkPickData.h"

#include <bit>
#include <cctype>

#define I18N_KEY_PREFIX "feature.snow_deformation."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SnowDeformation::Settings,
	Enabled,
	IncludeNPCs,
	IncludeObjects,
	IncludeHands,
	WeightResponse,
	SnowDrag,
	DensityFloor,
	SnowDragStrength,
	SnowSlowsMovers,
	SnowSlowStrength,
	UseSnowCover,
	SoftGround,
	SurfaceEnabled,
	SurfaceDepth,
	SurfaceRadius,
	SurfaceRim,
	SurfaceLifetime,
	SurfaceTextureOverrides,
	SurfaceFormOverrides,
	DisplaceShadows,
	SinkActors,
	BlanketHeight,
	Depth,
	Lifetime,
	TrianglePixels)

namespace
{
	constexpr float kRimHeight = 0.2f;
	constexpr float kRimWidth = 0.7f;
	constexpr float kShoulder = 0.4f;
	constexpr float kChurn = 0.8f;
	constexpr float kRimNoise = 0.6f;
	constexpr float kSnowfallRefill = 0.05f;
	constexpr float kFootReach = 48.0f;
	constexpr float kGroundClearance = 2.0f;
	constexpr float kMaxTessellation = 64.0f;
	constexpr float kDetailDistance = 512.0f;
	constexpr float kMinSpacing = 2.0f;
	constexpr float kAmplitudePixels = 4.0f;
	constexpr float kMinNormalZ = 0.8f;
	constexpr float kCapFloor = 8.0f;
	constexpr float kCapClearance = 4.0f;
	constexpr uint32_t kCapRaysPerFrame = 32;
	constexpr uint64_t kCapRefreshFrames = 1024;
	constexpr float kObjectReach = 576.0f;
	constexpr uint64_t kObjectScanFrames = 12;
	constexpr size_t kMaxObjectRefs = 256;
	constexpr size_t kMaxObjectShapes = 3;
	constexpr float kImpactReferenceSpeed = 400.0f;
	constexpr float kMaxImpactScale = 2.0f;
	constexpr float kLightPressure = 0.001f;
	constexpr float kHeavyPressure = 0.03f;
	constexpr float kMinWeightScale = 0.05f;
	constexpr size_t kMaxObjectSamples = 16;
	constexpr float kRollDragScale = 2.0f;
	constexpr float kFloorSpring = 6.0f;
	constexpr float kFloorMaxRise = 60.0f;
	constexpr float kFloorMinHeight = 1.0f;
	constexpr float kFloorTolerance = 0.5f;
	constexpr float kFloorDropMargin = 2.0f;
	constexpr float kRestSpeedSquared = 1e-4f;
	constexpr float kMaxDragStrength = 10.0f;
	constexpr float kSlowLegFraction = 0.35f;
	constexpr float kSlowMinLeg = 16.0f;
	constexpr float kMaxSlowStrength = 0.9f;
	constexpr float kSlowResponse = 0.3f;
	constexpr float kSlowMinCut = 0.05f;
	constexpr float kSlowMinCoverage = 0.5f;
	constexpr float kHandRange = 800.0f;
	constexpr float kHandBrushMotion = 0.25f;
	constexpr float kHandMinRadius = 4.0f;
	constexpr float kHeldItemMinRadius = 3.0f;
	constexpr float kHandCapsuleLength = 24.0f;
	constexpr size_t kMaxHandStamps = 8;
	constexpr size_t kMaxCapsuleSamples = 4;
	constexpr float kHeatMelt = 0.85f;
	constexpr float kHeatDepthScale = 0.8f;
	constexpr float kTorchRadius = 40.0f;
	constexpr float kTorchScale = 0.45f;
	constexpr float kImpactReach = 2800.0f;
	constexpr float kImpactRadius = 36.0f;
	constexpr float kImpactDepth = 32.0f;
	constexpr float kShoutRange = 1200.0f;
	constexpr float kShoutWidth = 500.0f;
	constexpr float kShoutDepth = 24.0f;
	constexpr float kExplosionRadiusScale = 0.5f;
	constexpr float kExplosionMaxRadius = 256.0f;
	constexpr float kExplosionDepth = 18.0f;
	constexpr float kImpactRimScale = 0.1f;
	constexpr float kImpactSnowMelt = 0.3f;
	constexpr float kImpactMaxDepth = 64.0f;
	constexpr uint8_t kKindPress = 0;
	constexpr uint8_t kKindMelt = 1;
	constexpr uint8_t kKindWade = 2;
	constexpr uint8_t kKindProbe = 3;
	constexpr float kProbeMaxRadius = 12.0f;
	constexpr float kWadeMinDepth = 0.5f;
	constexpr float kWadeReachMargin = 8.0f;
	constexpr float kMaxContactMotion = 96.0f;
	constexpr uint8_t kImpactProjectile = 0;
	constexpr uint8_t kImpactShout = 1;
	constexpr uint8_t kImpactExplosion = 2;
	constexpr uint8_t kElementForce = 0;
	constexpr uint8_t kElementFire = 1;
	constexpr uint8_t kElementFrost = 2;
	constexpr uint8_t kElementShock = 3;
	constexpr float kActiveEpsilon = 0.02f;
	constexpr float kMaxDeltaTime = 0.25f;
	constexpr float kMaxActorMotion = 48.0f;
	constexpr uint64_t kMotionForgetFrames = 120;
	constexpr uint64_t kShapeAuditFrames = 60;
	constexpr float kFadeStartTiles = 11.5f;
	constexpr float kFadeEndTiles = 14.8f;
	constexpr float kReposeRate = 0.1f;
	constexpr float kReposeSlope = 1.19175f;
	constexpr float kSnowfallReposeRate = 0.2f;
	constexpr float kSnowfallReposeSlope = 0.57735f;
	constexpr float kBoundDepth = 2.0f;
	constexpr float kFootLength = 1.3f;
	constexpr float kFootAspect = 0.5f;
	constexpr float kSlopeProbe = 48.0f;
	constexpr float kBelowGroundLimit = 32.0f;
	constexpr float kProbeSpan = 0.5f;
	constexpr float kSinkResponse = 0.12f;
	constexpr float kSinkHold = 0.6f;
	constexpr float kMinSink = 0.05f;
	constexpr float kMaxSink = 64.0f;
	constexpr float kBlanketFadeStart = 3072.0f;
	constexpr float kBlanketFadeEnd = 3968.0f;
	constexpr float kBlanketSpacing = 32.0f;
	constexpr uint32_t kBlanketLandBudget = 1024;
	constexpr uint64_t kBlanketRetryFrames = 60;
	constexpr int32_t kFlagFresh = 1;
	constexpr int32_t kFlagClear = 2;
	constexpr int32_t kFlagSeed = 4;
	constexpr UINT kVRValuesSlot = 13;

	REX::W32::D3D11_PRIMITIVE_TOPOLOGY& ShadowStateTopology()
	{
		auto* shadowState = globals::game::shadowState;
		return globals::game::isVR ? shadowState->GetVRRuntimeData().topology : shadowState->GetRuntimeData().topology;
	}

	using PackedFloat4 = SnowDeformation::PackedFloat4;

	struct alignas(16) UpdateParams
	{
		PackedFloat4 Control;
		PackedFloat4 Shape;
		PackedFloat4 Options;
		PackedFloat4 EyeOffset;
		PackedFloat4 Probe;
		int32_t OriginCell[4];
		int32_t BlanketCell[4];
		PackedFloat4 BlanketShape;
		PackedFloat4 BlanketFade;
		PackedFloat4 Coarse;
		PackedFloat4 SurfaceResponse[8];
		PackedFloat4 Stamps[SnowDeformation::kMaxCandidates];
		PackedFloat4 StampShape[SnowDeformation::kMaxCandidates];
		PackedFloat4 StampMotion[SnowDeformation::kMaxCandidates];
		PackedFloat4 StampSurface[SnowDeformation::kMaxCandidates];
		PackedFloat4 StampBounds[SnowDeformation::kMaxCandidates];
		PackedFloat4 Selection;
		PackedFloat4 StampCandidate[SnowDeformation::kMaxCandidates];
	};
	STATIC_ASSERT_ALIGNAS_16(UpdateParams);
	static_assert(sizeof(UpdateParams) <= 65536);

	struct alignas(16) DrawParams
	{
		PackedFloat4 InverseRow0;
		PackedFloat4 InverseRow1;
		PackedFloat4 InverseRow2;
		PackedFloat4 Translation;
		PackedFloat4 DepthColumn;
		PackedFloat4 WindowOffset;
		PackedFloat4 EyePosition;
		PackedFloat4 FieldParams;
		PackedFloat4 FadeParams;
		PackedFloat4 TessParams;
		PackedFloat4 RangeParams;
		int32_t SlotParams[4];
		PackedFloat4 BlanketParams;
		PackedFloat4 WindowOffset1;
		PackedFloat4 FieldParams1;
		PackedFloat4 FadeParams1;
		int32_t SlotParams1[4];
		PackedFloat4 BlanketWindow;
		PackedFloat4 DetailParams;
		PackedFloat4 InverseRow0R;
		PackedFloat4 InverseRow1R;
		PackedFloat4 InverseRow2R;
		PackedFloat4 TranslationR;
		PackedFloat4 DepthColumnR;
		PackedFloat4 WindowOffsetR;
		PackedFloat4 EyePositionR;
	};
	STATIC_ASSERT_ALIGNAS_16(DrawParams);
	static_assert(sizeof(DrawParams) == 26 * 16);

	struct TileEntry
	{
		int32_t packed = 0;
		int32_t tileX = 0;
		int32_t tileY = 0;
		int32_t pad = 0;
	};
	static_assert(sizeof(TileEntry) == 16);

	struct ExpectedElement
	{
		const char* semantic;
		uint32_t index;
		uint32_t reg;
		uint8_t mask;
		uint32_t type = 3;
	};

	constexpr ExpectedElement kLightingLayout[] = {
		{ "SV_POSITION", 0, 0, 0xF },
		{ "TEXCOORD", 0, 1, 0xF },
		{ "TEXCOORD", 1, 2, 0x7 },
		{ "TEXCOORD", 2, 3, 0x7 },
		{ "TEXCOORD", 3, 4, 0x7 },
		{ "TEXCOORD", 6, 5, 0xF },
		{ "TEXCOORD", 7, 6, 0xF },
		{ "POSITION", 1, 7, 0xF },
		{ "POSITION", 2, 8, 0xF },
		{ "COLOR", 0, 9, 0xF },
		{ "COLOR", 1, 10, 0xF },
		{ "TEXCOORD", 12, 11, 0xF },
	};

	constexpr ExpectedElement kDepthLayout[] = {
		{ "SV_POSITION", 0, 0, 0xF },
	};

	constexpr ExpectedElement kLightingLayoutVR[] = {
		{ "SV_POSITION", 0, 0, 0xF },
		{ "TEXCOORD", 0, 1, 0xF },
		{ "TEXCOORD", 1, 2, 0x7 },
		{ "TEXCOORD", 2, 3, 0x7 },
		{ "TEXCOORD", 3, 4, 0x7 },
		{ "TEXCOORD", 6, 5, 0xF },
		{ "TEXCOORD", 7, 6, 0xF },
		{ "POSITION", 1, 7, 0xF },
		{ "POSITION", 2, 8, 0xF },
		{ "COLOR", 0, 9, 0xF },
		{ "COLOR", 1, 10, 0xF },
		{ "SV_ClipDistance", 0, 11, 0x1 },
		{ "SV_CullDistance", 0, 11, 0x2 },
		{ "TEXCOORD", 12, 12, 0xF },
	};

	constexpr ExpectedElement kDepthLayoutVR[] = {
		{ "SV_POSITION", 0, 0, 0xF },
		{ "SV_ClipDistance", 0, 1, 0x1 },
		{ "SV_CullDistance", 0, 1, 0x2 },
		{ "EYEIDX", 0, 2, 0x1, 1 },
	};

	constexpr ExpectedElement kDepthLayoutVRStock[] = {
		{ "SV_POSITION", 0, 0, 0xF },
		{ "EYEIDX", 0, 1, 0x1, 1 },
		{ "SV_ClipDistance", 0, 2, 0x1 },
		{ "SV_CullDistance", 0, 2, 0x2 },
	};

	template <class T>
	bool ReadValue(const uint8_t* a_data, size_t a_size, size_t a_offset, T& a_value)
	{
		if (a_offset > a_size || a_size - a_offset < sizeof(T))
			return false;
		std::memcpy(&a_value, a_data + a_offset, sizeof(T));
		return true;
	}

	struct ParsedElement
	{
		std::string name;
		uint32_t index = 0;
		uint32_t reg = 0;
		uint32_t type = 0;
		uint8_t mask = 0;
	};

	bool ParseLayout(const void* a_bytecode, size_t a_size, std::vector<ParsedElement>& a_elements, bool a_input = false)
	{
		const auto* bytes = static_cast<const uint8_t*>(a_bytecode);
		uint32_t chunkCount = 0;
		if (!bytes || a_size < 32 || std::memcmp(bytes, "DXBC", 4) != 0 || !ReadValue(bytes, a_size, 28, chunkCount))
			return false;

		for (uint32_t chunk = 0; chunk < chunkCount; ++chunk) {
			uint32_t chunkOffset = 0;
			uint32_t chunkSize = 0;
			if (!ReadValue(bytes, a_size, 32 + static_cast<size_t>(chunk) * 4, chunkOffset) || !ReadValue(bytes, a_size, static_cast<size_t>(chunkOffset) + 4, chunkSize))
				return false;
			const auto* tag = bytes + chunkOffset;
			const bool osgn = std::memcmp(tag, a_input ? "ISGN" : "OSGN", 4) == 0;
			const bool osg5 = !a_input && std::memcmp(tag, "OSG5", 4) == 0;
			const bool osg1 = std::memcmp(tag, a_input ? "ISG1" : "OSG1", 4) == 0;
			if (!osgn && !osg5 && !osg1)
				continue;

			const size_t dataOffset = static_cast<size_t>(chunkOffset) + 8;
			if (dataOffset > a_size || a_size - dataOffset < chunkSize)
				return false;
			const auto* data = bytes + dataOffset;
			uint32_t elementCount = 0;
			if (!ReadValue(data, chunkSize, 0, elementCount) || elementCount > 32)
				return false;

			const size_t stride = osgn ? 24 : (osg5 ? 28 : 32);
			const size_t fieldOffset = osgn ? 0 : 4;
			a_elements.clear();
			for (uint32_t i = 0; i < elementCount; ++i) {
				const size_t element = 8 + static_cast<size_t>(i) * stride + fieldOffset;
				uint32_t nameOffset = 0, semanticIndex = 0, componentType = 0, reg = 0, stream = 0;
				uint8_t mask = 0;
				if (!ReadValue(data, chunkSize, element, nameOffset) || !ReadValue(data, chunkSize, element + 4, semanticIndex) ||
					!ReadValue(data, chunkSize, element + 12, componentType) || !ReadValue(data, chunkSize, element + 16, reg) ||
					!ReadValue(data, chunkSize, element + 20, mask))
					return false;
				if (!osgn && !ReadValue(data, chunkSize, element - 4, stream))
					return false;
				if (nameOffset >= chunkSize || stream != 0)
					return false;
				const auto* name = reinterpret_cast<const char*>(data + nameOffset);
				const size_t nameLength = strnlen(name, chunkSize - nameOffset);
				if (nameLength == chunkSize - nameOffset)
					return false;
				a_elements.push_back({ std::string(name, nameLength), semanticIndex, reg, componentType, static_cast<uint8_t>(mask & 0xF) });
			}
			return true;
		}
		return false;
	}

	// Validate the actual compiled DS output, rather than assuming that regenerated
	// HLSL reproduces the register packing of the original vertex shader.
	bool SameSignature(const std::vector<ParsedElement>& a, const std::vector<ParsedElement>& b)
	{
		return a.size() == b.size() && std::ranges::all_of(a, [&](const auto& e) {
			return std::ranges::any_of(b, [&](const auto& f) {
				return _stricmp(e.name.c_str(), f.name.c_str()) == 0 && e.index == f.index && e.reg == f.reg && e.type == f.type && e.mask == f.mask;
			});
		});
	}

	bool StaticPixelCompatible(ID3D11PixelShader* a_pixel, ID3DBlob* a_domain)
	{
		if (!a_pixel || !a_domain)
			return false;
		std::array<uint8_t, 4096> signature{};
		UINT size = static_cast<UINT>(signature.size());
		if (FAILED(a_pixel->GetPrivateData(Util::kLightingInputSignature, &size, signature.data())))
			return false;
		std::vector<ParsedElement> input, output;
		if (!ParseLayout(signature.data(), size, input, true) || !ParseLayout(a_domain->GetBufferPointer(), a_domain->GetBufferSize(), output))
			return false;
		return std::ranges::all_of(input, [&](const auto& e) {
			// These inputs originate at the rasterizer rather than the DS.
			if (_stricmp(e.name.c_str(), "SV_IsFrontFace") == 0 || _stricmp(e.name.c_str(), "SV_PrimitiveID") == 0 || _stricmp(e.name.c_str(), "SV_SampleIndex") == 0 || _stricmp(e.name.c_str(), "SV_Coverage") == 0)
				return true;
			return std::ranges::any_of(output, [&](const auto& f) {
				return _stricmp(e.name.c_str(), f.name.c_str()) == 0 && e.index == f.index && e.reg == f.reg && e.type == f.type && (e.mask & f.mask) == e.mask;
			});
		});
	}

	bool MatchesLayout(const void* a_bytecode, size_t a_size, std::span<const ExpectedElement> a_layout)
	{
		std::vector<ParsedElement> elements;
		if (!ParseLayout(a_bytecode, a_size, elements) || elements.size() != a_layout.size())
			return false;
		for (size_t i = 0; i < elements.size(); ++i) {
			const auto& parsed = elements[i];
			const auto& expected = a_layout[i];
			if (_stricmp(parsed.name.c_str(), expected.semantic) != 0 || parsed.index != expected.index || parsed.reg != expected.reg || parsed.mask != expected.mask || parsed.type != expected.type)
				return false;
		}
		return true;
	}

	bool GenerateDecalLayout(const std::vector<ParsedElement>& a_elements, std::string& a_layout, std::string& a_outLayout, std::string& a_fields, std::string& a_world, std::string& a_worldPosition, bool& a_hasDistances, bool a_static = false, bool a_lighting = false)
	{
		bool position = false;
		bool hasPenetration = false;
		bool hasDisplacement = false;
		for (size_t i = 0; i < a_elements.size(); ++i) {
			const auto& element = a_elements[i];
			const int components = std::popcount(static_cast<unsigned>(element.mask));
			if (components < 1 || (a_static && element.type != 3))
				return false;
			const bool clip = _stricmp(element.name.c_str(), "SV_POSITION") == 0 && element.index == 0;
			const bool clipDistance = _stricmp(element.name.c_str(), "SV_ClipDistance") == 0 && element.index == 0;
			const bool cullDistance = _stricmp(element.name.c_str(), "SV_CullDistance") == 0 && element.index == 0;
			const char* type = element.type == 3 ? "float" : (element.type == 1 ? "uint" : "int");
			const std::string field = clip ? std::string("Position") : (clipDistance ? std::string("ClipDistance") : (cullDistance ? std::string("CullDistance") : std::format("f{}", i)));
			const std::string declaration = std::format("{}{} {} : {}{};", type, components > 1 ? std::to_string(components) : std::string(), field, element.name, element.index);
			if (clipDistance || cullDistance) {
				if (components != 1 || element.type != 3)
					return false;
				a_outLayout += declaration;
				if (clipDistance) {
					a_layout += "float4 ClipCull : TEXCOORD31;";
					a_hasDistances = true;
				}
				continue;
			}
			a_layout += declaration;
			a_outLayout += declaration;
			if (clip) {
				position = components == 4 && element.type == 3;
				continue;
			}
			a_fields += std::format("{}({});", element.type == 3 ? "SD_INTERPOLATE" : "SD_COPY", field);
			if (a_static && a_lighting && element.type == 3 && components == 4 && _stricmp(element.name.c_str(), "TEXCOORD") == 0 && element.index == 12) {
				a_world += std::format("output.{}.w = penetration;", field);
				hasPenetration = true;
			}
			if (a_static && a_lighting && element.type == 3 && components == 1 && _stricmp(element.name.c_str(), "TEXCOORD") == 0 && element.index == 16) {
				a_world += std::format("output.{} = displacement;", field);
				hasDisplacement = true;
			}
			if (element.type == 3 && components >= 3 && _stricmp(element.name.c_str(), "POSITION") == 0 && (element.index == 1 || element.index == 2))
				a_world += std::format("output.{}.z += {};", field, a_static && a_lighting && element.index == 2 ? "previousDisplacement" : "displacement");
			if (element.type == 3 && components >= 3 && _stricmp(element.name.c_str(), "POSITION") == 0 && element.index == 1)
				a_worldPosition = field;
		}
		return position && (!a_static || !a_lighting || (hasPenetration && hasDisplacement && !a_worldPosition.empty()));
	}

	bool IsLandscapeGeometry(RE::BSGeometry* a_geometry)
	{
		if (!a_geometry || a_geometry->GetGeometryRuntimeData().skinInstance)
			return false;
		auto property = a_geometry->GetGeometryRuntimeData().shaderProperty.get();
		auto material = property ? property->GetBaseMaterial() : nullptr;
		if (!material)
			return false;
		const auto feature = material->GetFeature();
		return feature == RE::BSShaderMaterial::Feature::kMultiTexLand || feature == RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend;
	}

	bool IsVanillaSnow(RE::MATERIAL_ID a_material)
	{
		return a_material == RE::MATERIAL_ID::kSnow || a_material == RE::MATERIAL_ID::kSnowStairs;
	}

	float LandNormalZ(RE::TES* a_tes, const RE::NiPoint3& a_position, float a_landZ)
	{
		float heightX0 = a_landZ, heightX1 = a_landZ, heightY0 = a_landZ, heightY1 = a_landZ;
		a_tes->GetLandHeight(RE::NiPoint3(a_position.x - kSlopeProbe, a_position.y, a_position.z), heightX0);
		a_tes->GetLandHeight(RE::NiPoint3(a_position.x + kSlopeProbe, a_position.y, a_position.z), heightX1);
		a_tes->GetLandHeight(RE::NiPoint3(a_position.x, a_position.y - kSlopeProbe, a_position.z), heightY0);
		a_tes->GetLandHeight(RE::NiPoint3(a_position.x, a_position.y + kSlopeProbe, a_position.z), heightY1);
		const float slopeX = (heightX1 - heightX0) / (2.0f * kSlopeProbe);
		const float slopeY = (heightY1 - heightY0) / (2.0f * kSlopeProbe);
		return 1.0f / std::sqrt(1.0f + slopeX * slopeX + slopeY * slopeY);
	}

	bool IsActorLayer(RE::COL_LAYER a_layer)
	{
		return a_layer == RE::COL_LAYER::kCharController || a_layer == RE::COL_LAYER::kBiped || a_layer == RE::COL_LAYER::kBipedNoCC || a_layer == RE::COL_LAYER::kDeadBip;
	}

	float MeshCap(RE::TES* a_tes, float a_x, float a_y, float a_landZ, float a_height)
	{
		const float scale = RE::bhkWorld::GetWorldScale();
		RE::bhkPickData pick{};
		pick.rayInput.from = RE::hkVector4(a_x * scale, a_y * scale, (a_landZ + a_height + kCapFloor) * scale, 0.0f);
		pick.rayInput.to = RE::hkVector4(a_x * scale, a_y * scale, (a_landZ + kCapFloor) * scale, 0.0f);
		pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kLOS);
		a_tes->Pick(pick);
		if (!pick.rayOutput.HasHit())
			return 1.0f;
		const auto layer = pick.rayOutput.rootCollidable->GetCollisionLayer();
		if (IsActorLayer(layer) || layer == RE::COL_LAYER::kTerrain || layer == RE::COL_LAYER::kGround)
			return 1.0f;
		const float above = a_height + kCapFloor - a_height * std::clamp(pick.rayOutput.hitFraction, 0.0f, 1.0f);
		return std::clamp((above - kCapFloor - kCapClearance) / a_height, 0.0f, 1.0f);
	}

	bool ClassifyElement(RE::MagicItem* a_spell, uint8_t& a_element)
	{
		if (!a_spell)
			return false;
		bool physical = false;
		for (const auto effect : a_spell->effects) {
			const auto base = effect ? effect->baseEffect : nullptr;
			if (!base || !base->IsHostile())
				continue;
			const auto& data = base->data;
			if (data.resistVariable == RE::ActorValue::kResistFire) {
				a_element = kElementFire;
				return true;
			}
			if (data.resistVariable == RE::ActorValue::kResistFrost) {
				a_element = kElementFrost;
				return true;
			}
			if (data.resistVariable == RE::ActorValue::kResistShock) {
				a_element = kElementShock;
				return true;
			}
			physical = physical || data.archetype == RE::EffectArchetypes::ArchetypeID::kStagger || data.archetype == RE::EffectArchetypes::ArchetypeID::kConcussion;
		}
		a_element = kElementForce;
		return physical;
	}

	bool GroundShout(RE::MagicItem* a_spell)
	{
		if (!a_spell || a_spell->GetSpellType() != RE::MagicSystem::SpellType::kVoicePower)
			return false;
		for (const auto effect : a_spell->effects) {
			const auto base = effect ? effect->baseEffect : nullptr;
			if (!base)
				continue;
			const auto projectile = base->data.projectileBase;
			if ((projectile && (projectile->IsCone() || projectile->IsFlamethrower())) || base->data.archetype == RE::EffectArchetypes::ArchetypeID::kStagger ||
				base->data.archetype == RE::EffectArchetypes::ArchetypeID::kConcussion)
				return true;
		}
		return false;
	}

	RE::FormID SpaceOf(RE::TESObjectREFR* a_ref)
	{
		auto cell = a_ref ? a_ref->GetParentCell() : nullptr;
		if (!cell)
			return 0;
		auto world = cell->GetRuntimeData().worldSpace;
		return world ? world->GetFormID() : cell->GetFormID();
	}

	bool IsFinite(const RE::NiPoint3& a_point)
	{
		return std::isfinite(a_point.x) && std::isfinite(a_point.y) && std::isfinite(a_point.z);
	}

	struct ShapeSegment
	{
		RE::NiPoint3 low;
		RE::NiPoint3 high;
		float radius = 0.0f;
	};

	struct ShapeFrame
	{
		const RE::hkpShape* shape = nullptr;
		float axes[3][4];
		float origin[4];
		float scale = 1.0f;

		RE::NiPoint3 ToWorld(const RE::hkVector4& a_local) const
		{
			float local[4];
			_mm_storeu_ps(local, a_local.quad);
			return RE::NiPoint3(
				(origin[0] + axes[0][0] * local[0] + axes[1][0] * local[1] + axes[2][0] * local[2]) * scale,
				(origin[1] + axes[0][1] * local[0] + axes[1][1] * local[1] + axes[2][1] * local[2]) * scale,
				(origin[2] + axes[0][2] * local[0] + axes[1][2] * local[1] + axes[2][2] * local[2]) * scale);
		}

		/** @brief Half extent of the shape along world axis a_axis, in world units. */
		float Extent(uint32_t a_axis) const
		{
			const RE::hkVector4 positive{ axes[0][a_axis], axes[1][a_axis], axes[2][a_axis], 0.0f };
			const RE::hkVector4 negative{ -axes[0][a_axis], -axes[1][a_axis], -axes[2][a_axis], 0.0f };
			return 0.5f * (shape->GetMaximumProjection(positive) + shape->GetMaximumProjection(negative)) * scale;
		}
	};

	bool LoadShapeFrame(RE::bhkNiCollisionObject* a_object, ShapeFrame& a_frame)
	{
		auto rigid = a_object && a_object->body ? a_object->body->AsBhkRigidBody() : nullptr;
		auto body = rigid ? skyrim_cast<RE::hkpRigidBody*>(rigid->referencedObject.get()) : nullptr;
		a_frame.shape = body ? body->collidable.GetShape() : nullptr;
		if (!a_frame.shape)
			return false;
		RE::hkTransform transform;
		rigid->GetTransform(transform);
		_mm_storeu_ps(a_frame.axes[0], transform.rotation.col0.quad);
		_mm_storeu_ps(a_frame.axes[1], transform.rotation.col1.quad);
		_mm_storeu_ps(a_frame.axes[2], transform.rotation.col2.quad);
		_mm_storeu_ps(a_frame.origin, transform.translation.quad);
		a_frame.scale = RE::bhkWorld::GetWorldScaleInverse();
		return true;
	}

	// Actor stamps use the contacting part of the shape, not the enclosing sphere used by other features.
	struct ActorFootprint
	{
		RE::NiPoint3 centre;
		float landZ = 0.0f;
		float supportZ = 0.0f;
		float halfLength = 0.0f;
		float halfWidth = 0.0f;
		float forwardX = 1.0f;
		float forwardY = 0.0f;
	};

	enum class ContactProjection
	{
		Unsupported,
		Airborne,
		Pressed
	};

	bool ConvexActorShape(const RE::hkpShape* a_shape)
	{
		switch (a_shape->type) {
		case RE::hkpShapeType::kSphere:
		case RE::hkpShapeType::kBox:
		case RE::hkpShapeType::kCylinder:
		case RE::hkpShapeType::kConvexVertices:
		case RE::hkpShapeType::kTriangle:
			return true;
		default:
			return false;
		}
	}

	// Support along +/- a world direction: convert to body-local axes, then restore world translation.
	bool ProjectionRange(const ShapeFrame& a_frame, float x, float y, float z, float& a_low, float& a_high)
	{
		const RE::hkVector4 direction{
			a_frame.axes[0][0] * x + a_frame.axes[0][1] * y + a_frame.axes[0][2] * z,
			a_frame.axes[1][0] * x + a_frame.axes[1][1] * y + a_frame.axes[1][2] * z,
			a_frame.axes[2][0] * x + a_frame.axes[2][1] * y + a_frame.axes[2][2] * z, 0.0f };
		float local[4];
		_mm_storeu_ps(local, direction.quad);
		const float origin = a_frame.origin[0] * x + a_frame.origin[1] * y + a_frame.origin[2] * z;
		a_low = (origin - a_frame.shape->GetMaximumProjection(RE::hkVector4{ -local[0], -local[1], -local[2], 0.0f })) * a_frame.scale;
		a_high = (origin + a_frame.shape->GetMaximumProjection(direction)) * a_frame.scale;
		return std::isfinite(a_low) && std::isfinite(a_high) && a_high >= a_low && a_high - a_low <= 256.0f;
	}

	bool BuildConvexSupport(const ShapeFrame& frame, std::array<PackedFloat4, SnowDeformation::kConvexSupportSamples>& points)
	{
		const auto support = [&](float x,float y,float z) {
			const float length=std::sqrt(x*x+y*y+z*z);
			return frame.shape->GetMaximumProjection(RE::hkVector4{x/length,y/length,z/length,0.0f})*length*frame.scale;
		};
		constexpr float epsilon=0.002f;
		uint32_t count=0;
		for (int z=-1;z<=1;++z) for (int y=-1;y<=1;++y) for (int x=-1;x<=1;++x) {
			if (!(x||y||z)) continue;
			const float dx=static_cast<float>(x),dy=static_cast<float>(y),dz=static_cast<float>(z);
			// The gradient of the convex support function is a supporting point;
			// at a tie, the symmetric difference gives a point on the support face.
			PackedFloat4 p{(support(dx+epsilon,dy,dz)-support(dx-epsilon,dy,dz))/(2*epsilon),
				(support(dx,dy+epsilon,dz)-support(dx,dy-epsilon,dz))/(2*epsilon),
				(support(dx,dy,dz+epsilon)-support(dx,dy,dz-epsilon))/(2*epsilon),0};
			if (!std::isfinite(p.x)||!std::isfinite(p.y)||!std::isfinite(p.z)||std::max({std::abs(p.x),std::abs(p.y),std::abs(p.z)})>256.0f) return false;
			points[count++]=p;
		}
		return count==points.size();
	}

	PackedFloat4 ConvexRotation(const ShapeFrame& frame)
	{
		// DirectX row-vector rotation matrix rows are the local axes in world space.
		DirectX::XMFLOAT3X3 matrix{};
		for (size_t i=0;i<3;++i) for (size_t j=0;j<3;++j) matrix.m[i][j]=frame.axes[i][j];
		DirectX::XMFLOAT4 quaternion{};
		DirectX::XMStoreFloat4(&quaternion,DirectX::XMQuaternionNormalize(DirectX::XMQuaternionRotationMatrix(DirectX::XMLoadFloat3x3(&matrix))));
		return {quaternion.x,quaternion.y,quaternion.z,quaternion.w};
	}

	// Retain the old sphere fallback for unsupported shapes. Recover a conservative bound if the old
	// scalar-radius helper cannot describe a supported convex shape (e.g. symmetric support values).
	bool ActorShapeBound(RE::bhkNiCollisionObject* a_object, RE::NiPoint3& a_centre, float& a_radius)
	{
		if (Util::GetShapeBound(a_object, a_centre, a_radius) && IsFinite(a_centre) && a_radius > 0.0f && a_radius <= 128.0f)
			return true;
		ShapeFrame frame;
		if (!LoadShapeFrame(a_object, frame) || !ConvexActorShape(frame.shape))
			return false;
		float x0, x1, y0, y1, z0, z1;
		if (!ProjectionRange(frame, 1, 0, 0, x0, x1) || !ProjectionRange(frame, 0, 1, 0, y0, y1) || !ProjectionRange(frame, 0, 0, 1, z0, z1))
			return false;
		a_centre = RE::NiPoint3((x0 + x1) * 0.5f, (y0 + y1) * 0.5f, (z0 + z1) * 0.5f);
		a_radius = 0.5f * std::sqrt((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0) + (z1 - z0) * (z1 - z0));
		return IsFinite(a_centre) && a_radius > 0.0f && a_radius <= 128.0f;
	}

	ContactProjection ProjectActorContact(RE::TES* a_tes, RE::bhkNiCollisionObject* a_object, float a_lift, float a_maxZ, ActorFootprint& a_out)
	{
		ShapeFrame frame;
		if (!LoadShapeFrame(a_object, frame))
			return ContactProjection::Unsupported;
		if (frame.shape->type == RE::hkpShapeType::kCapsule) {
			const auto* capsule = static_cast<const RE::hkpCapsuleShape*>(frame.shape);
			const float radius = capsule->radius * frame.scale;
			RE::NiPoint3 a = frame.ToWorld(capsule->vertexA);
			RE::NiPoint3 b = frame.ToWorld(capsule->vertexB);
			a.z += a_lift;
			b.z += a_lift;
			if (!IsFinite(a) || !IsFinite(b) || !std::isfinite(radius) || radius <= 0.0f || radius > 128.0f)
				return ContactProjection::Unsupported;
			if (std::min(a.z, b.z) - radius > a_maxZ)
				return ContactProjection::Airborne;

			// Sample endpoints and midpoint; clip each half independently so a lifted limb doesn't print its full length.
			const RE::NiPoint3 points[3] = { a, a + (b - a) * 0.5f, b };
			float ground[3]{};
			float clearance[3]{};
			bool valid[3]{};
			for (size_t i = 0; i < 3; ++i) {
				if (i > 0 && points[i].x == points[i - 1].x && points[i].y == points[i - 1].y) {
					ground[i] = ground[i - 1];
					valid[i] = valid[i - 1];
				} else {
					valid[i] = a_tes->GetLandHeight(points[i], ground[i]) && std::isfinite(ground[i]);
				}
				clearance[i] = points[i].z - radius - ground[i];
			}
			float first = 0.0f, lastContact = -1.0f;
			for (size_t i = 0; i < 2; ++i) {
				float low, high;
				if (!valid[i] || !valid[i + 1] || !SnowDeformationMath::ClipContactInterval(clearance[i], clearance[i + 1], -kBelowGroundLimit, kGroundClearance, low, high))
					continue;
				low = (static_cast<float>(i) + low) * 0.5f;
				high = (static_cast<float>(i) + high) * 0.5f;
				if (lastContact >= first && low <= lastContact + 1e-5f)
					lastContact = std::max(lastContact, high);
				else if (lastContact < first || high - low > lastContact - first) {
					first = low;
					lastContact = high;
				}
			}
			// A single valid sample can still leave a circular contact at a cell seam.
			int best = -1;
			for (int i = 0; i < 3; ++i) {
				if (valid[i] && clearance[i] >= -kBelowGroundLimit && clearance[i] <= kGroundClearance && points[i].z - radius <= a_maxZ && (best < 0 || std::abs(clearance[i]) < std::abs(clearance[best])))
					best = i;
			}
			if (lastContact < first) {
				if (best < 0)
					return ContactProjection::Airborne;
				first = lastContact = 0.5f * static_cast<float>(best);
			}
			RE::NiPoint3 p = a + (b - a) * first;
			RE::NiPoint3 q = a + (b - a) * lastContact;
			a_out.centre = p + (q - p) * 0.5f;
			const bool centreValid = a_tes->GetLandHeight(a_out.centre, a_out.landZ) && std::isfinite(a_out.landZ);
			const float centreClearance = a_out.centre.z - radius - a_out.landZ;
			if (!centreValid || centreClearance < -kBelowGroundLimit || centreClearance > kGroundClearance || a_out.centre.z - radius > a_maxZ) {
				if (best < 0)
					return ContactProjection::Airborne;
				p = q = a_out.centre = points[best];
				a_out.landZ = ground[best];
			}
			a_out.supportZ = a_out.centre.z - radius;
			const float span = std::hypot(q.x - p.x, q.y - p.y);
			a_out.halfLength = SnowDeformationMath::ContactHalfLength(radius, span);
			a_out.halfWidth = radius;
			if (span > 1e-3f) {
				a_out.forwardX = (q.x - p.x) / span;
				a_out.forwardY = (q.y - p.y) / span;
			}
			return a_out.halfLength <= 128.0f ? ContactProjection::Pressed : ContactProjection::Unsupported;
		}

		if (!ConvexActorShape(frame.shape))
			return ContactProjection::Unsupported;
		float z0, z1;
		if (!ProjectionRange(frame, 0, 0, 1, z0, z1))
			return ContactProjection::Unsupported;
		const float bottom = z0 + a_lift;
		if (bottom > a_maxZ)
			return ContactProjection::Airborne;

		// Choose a stable planar direction from the longest projected body-local axis.
		float longest = 0.0f;
		if (frame.shape->type != RE::hkpShapeType::kSphere) {
			for (size_t axis = 0; axis < 3; ++axis) {
				const float x = frame.axes[axis][0], y = frame.axes[axis][1], z = frame.axes[axis][2];
				const float planar = std::hypot(x, y);
				float lo, hi;
				if (planar > 1e-3f && ProjectionRange(frame, x, y, z, lo, hi) && (hi - lo) * planar > longest) {
					longest = (hi - lo) * planar;
					a_out.forwardX = x / planar;
					a_out.forwardY = y / planar;
				}
			}
		}
		const float fx = a_out.forwardX, fy = a_out.forwardY;
		float lo, hi, sideLo, sideHi;
		if (!ProjectionRange(frame, fx, fy, 0, lo, hi) || !ProjectionRange(frame, -fy, fx, 0, sideLo, sideHi))
			return ContactProjection::Unsupported;
		const float along = (lo + hi) * 0.5f, across = (sideLo + sideHi) * 0.5f;
		a_out.centre = RE::NiPoint3(along * fx - across * fy, along * fy + across * fx, bottom);
		a_out.supportZ = bottom;
		a_out.halfLength = (hi - lo) * 0.5f;
		a_out.halfWidth = (sideHi - sideLo) * 0.5f;
		if (!IsFinite(a_out.centre) || !(a_out.halfLength > 0.0f) || !(a_out.halfWidth > 0.0f))
			return ContactProjection::Unsupported;
		if (a_out.halfWidth > a_out.halfLength) {
			std::swap(a_out.halfLength, a_out.halfWidth);
			a_out.forwardX = -fy;
			a_out.forwardY = fx;
		}
		if (!a_tes->GetLandHeight(a_out.centre, a_out.landZ) || !std::isfinite(a_out.landZ))
			return ContactProjection::Airborne;
		const float clearance = bottom - a_out.landZ;
		return clearance >= -kBelowGroundLimit && clearance <= kGroundClearance ? ContactProjection::Pressed : ContactProjection::Airborne;
	}

	bool IsFootCollision(const RE::bhkNiCollisionObject* a_object)
	{
		const auto* node = a_object ? a_object->sceneObject : nullptr;
		const char* name = node ? node->name.c_str() : nullptr;
		if (!name)
			return false;
		const std::string_view view(name);
		const auto contains = [&](std::string_view needle) {
			return std::search(view.begin(), view.end(), needle.begin(), needle.end(), [](char a, char b) {
				return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
			}) != view.end();
		};
		return contains("foot") || contains("toe");
	}

	/** @brief Ground footprint of a collision shape in square world units: the shadow of a capsule, or the box around any other shape; 0 when unknown. */
	float ShapeFootprintArea(RE::bhkNiCollisionObject* a_object)
	{
		ShapeFrame frame;
		if (!LoadShapeFrame(a_object, frame))
			return 0.0f;
		if (frame.shape->type == RE::hkpShapeType::kCapsule) {
			const auto capsule = static_cast<const RE::hkpCapsuleShape*>(frame.shape);
			const RE::NiPoint3 a = frame.ToWorld(capsule->vertexA);
			const RE::NiPoint3 b = frame.ToWorld(capsule->vertexB);
			const float radius = capsule->radius * frame.scale;
			const float length = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
			return SnowDeformationMath::CapsuleFootprint(length, radius);
		}
		return SnowDeformationMath::BoxFootprint(frame.Extent(0), frame.Extent(1));
	}

	bool IsDynamicMotion(RE::hkpMotion::MotionType a_type)
	{
		switch (a_type) {
		case RE::hkpMotion::MotionType::kDynamic:
		case RE::hkpMotion::MotionType::kSphereInertia:
		case RE::hkpMotion::MotionType::kBoxInertia:
		case RE::hkpMotion::MotionType::kThinBoxInertia:
			return true;
		default:
			return false;
		}
	}

	float DownwardSpeed(RE::bhkNiCollisionObject* a_object)
	{
		auto rigid = a_object && a_object->body ? a_object->body->AsBhkRigidBody() : nullptr;
		auto body = rigid ? skyrim_cast<RE::hkpRigidBody*>(rigid->referencedObject.get()) : nullptr;
		if (!body || !IsDynamicMotion(body->motion.type.get()))
			return 0.0f;
		float linear[4];
		_mm_storeu_ps(linear, body->motion.linearVelocity.quad);
		return std::max(-linear[2] * RE::bhkWorld::GetWorldScaleInverse(), 0.0f);
	}

	bool GetShapeSegment(RE::bhkNiCollisionObject* a_object, const RE::NiPoint3& a_centre, ShapeSegment& a_segment)
	{
		ShapeFrame frame;
		if (!LoadShapeFrame(a_object, frame))
			return false;
		const auto shape = frame.shape;
		const float scale = frame.scale;

		if (shape->type == RE::hkpShapeType::kCapsule) {
			const auto capsule = static_cast<const RE::hkpCapsuleShape*>(shape);
			a_segment.low = frame.ToWorld(capsule->vertexA);
			a_segment.high = frame.ToWorld(capsule->vertexB);
			if (a_segment.low.z > a_segment.high.z)
				std::swap(a_segment.low, a_segment.high);
			a_segment.radius = capsule->radius * scale;
		} else {
			const float reach = shape->GetMaximumProjection(RE::hkVector4{ -frame.axes[0][2], -frame.axes[1][2], -frame.axes[2][2], 0.0f }) * scale;
			a_segment.radius = std::max(std::sqrt(std::max(frame.Extent(0) * frame.Extent(1), 0.0f)), 1.0f);
			a_segment.low = RE::NiPoint3(a_centre.x, a_centre.y, frame.origin[2] * scale - reach + a_segment.radius);
			a_segment.high = a_segment.low;
		}
		return IsFinite(a_segment.low) && IsFinite(a_segment.high) && a_segment.radius > 0.0f && a_segment.radius < 128.0f;
	}

	bool ClearPath(RE::TES* a_tes, const RE::NiPoint3& a_from, const RE::NiPoint3& a_to)
	{
		const float scale = RE::bhkWorld::GetWorldScale();
		RE::bhkPickData pick{};
		pick.rayInput.from = RE::hkVector4(a_from.x * scale, a_from.y * scale, a_from.z * scale, 0.0f);
		pick.rayInput.to = RE::hkVector4(a_to.x * scale, a_to.y * scale, a_to.z * scale, 0.0f);
		pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kLOS);
		a_tes->Pick(pick);
		return !pick.rayOutput.HasHit() || pick.rayOutput.hitFraction >= 0.98f;
	}

	struct Stroke
	{
		float x = 0.0f;
		float y = 0.0f;
		float motionX = 0.0f;
		float motionY = 0.0f;
		float radius = 0.0f;
		float strength = 0.0f;
	};

	struct Pattern
	{
		std::array<Stroke, 9> strokes{};
		size_t count = 0;
	};

	Pattern ExplosionPattern(float a_reach)
	{
		Pattern out{};
		if (!(a_reach > 0.0f) || !std::isfinite(a_reach))
			return out;
		out.strokes[out.count++] = { 0.0f, 0.0f, 0.0f, 0.0f, a_reach * 0.48f, 1.0f };
		for (int i = 0; i < 6; ++i) {
			const float angle = static_cast<float>(i) * 1.04719755f + 0.17f;
			const float x = std::cos(angle);
			const float y = std::sin(angle);
			out.strokes[out.count++] = { x * a_reach * 0.76f, y * a_reach * 0.76f, x * a_reach * 0.42f, y * a_reach * 0.42f, a_reach * 0.18f, (i % 2) ? 0.36f : 0.48f };
		}
		return out;
	}

	Pattern DirectionalPattern(float a_reach, float a_width, float a_forwardX, float a_forwardY, bool a_shout)
	{
		Pattern out{};
		const float length = std::hypot(a_forwardX, a_forwardY);
		if (!(a_reach > 0.0f) || !(a_width > 0.0f) || !std::isfinite(a_reach) || !std::isfinite(a_width) || !(length > 0.001f) || !std::isfinite(length))
			return out;
		const float fx = a_forwardX / length;
		const float fy = a_forwardY / length;
		const int lanes = a_shout ? 3 : 1;
		for (int lane = 0; lane < lanes; ++lane) {
			const float side = a_shout ? static_cast<float>(lane - 1) : 0.0f;
			for (int step = 0; step < 3; ++step) {
				const float t0 = static_cast<float>(step) / 3.0f;
				const float t1 = static_cast<float>(step + 1) / 3.0f;
				const float lateral0 = side * a_width * t0 * 0.52f;
				const float lateral1 = side * a_width * t1 * 0.52f;
				const float x0 = fx * a_reach * t0 - fy * lateral0;
				const float y0 = fy * a_reach * t0 + fx * lateral0;
				const float x1 = fx * a_reach * t1 - fy * lateral1;
				const float y1 = fy * a_reach * t1 + fx * lateral1;
				out.strokes[out.count++] = { x1, y1, x1 - x0, y1 - y0, a_width * (a_shout ? (0.14f + 0.13f * t1) : 0.5f), (1.0f - 0.5f * t1) * (side == 0.0f ? 1.0f : 0.65f) };
			}
		}
		return out;
	}

	bool LeavesAMark(RE::TESObjectREFR* a_ref)
	{
		if (auto projectile = a_ref->As<RE::Projectile>()) {
			const auto base = projectile->GetProjectileBase();
			const char* model = base ? base->GetModel() : nullptr;
			if (!model)
				return true;
			std::string_view name(model);
			if (const auto slash = name.find_last_of("/\\"); slash != std::string_view::npos)
				name.remove_prefix(slash + 1);
			return _strnicmp(name.data(), "bloodsprayprojectile", 20) != 0;
		}
		const auto base = a_ref->GetBaseObject();
		if (!base)
			return false;
		switch (base->GetFormType()) {
		case RE::FormType::Weapon:
		case RE::FormType::Armor:
		case RE::FormType::Ammo:
		case RE::FormType::Misc:
		case RE::FormType::Ingredient:
		case RE::FormType::AlchemyItem:
		case RE::FormType::Book:
		case RE::FormType::Scroll:
		case RE::FormType::SoulGem:
		case RE::FormType::KeyMaster:
		case RE::FormType::Apparatus:
		case RE::FormType::Light:
			return true;
		default:
			return false;
		}
	}

	bool IsReflectionPass()
	{
		return (globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)) != 0;
	}

	bool IsCameraDepthTechnique(uint32_t a_technique)
	{
		using enum RE::BSUtilityShader::Flags;
		constexpr uint32_t rejected = static_cast<uint32_t>(AlphaTest) | static_cast<uint32_t>(LodLandscape) | static_cast<uint32_t>(RenderNormal) |
		                              static_cast<uint32_t>(RenderNormalFalloff) | static_cast<uint32_t>(RenderNormalClamp) | static_cast<uint32_t>(RenderNormalClear) |
		                              static_cast<uint32_t>(RenderShadowmap) | static_cast<uint32_t>(RenderShadowmapClamped) | static_cast<uint32_t>(RenderShadowmapPb) |
		                              static_cast<uint32_t>(DepthWriteDecals) | static_cast<uint32_t>(DebugShadowSplit) | static_cast<uint32_t>(DebugColor) |
		                              static_cast<uint32_t>(RenderShadowmask) | static_cast<uint32_t>(RenderShadowmaskSpot) | static_cast<uint32_t>(RenderShadowmaskPb) |
		                              static_cast<uint32_t>(RenderShadowmaskDpb) | static_cast<uint32_t>(RenderBaseTexture) | static_cast<uint32_t>(TreeAnim) |
		                              static_cast<uint32_t>(LodObject) | static_cast<uint32_t>(LocalMapFogOfWar);
		return (a_technique & static_cast<uint32_t>(RenderDepth)) != 0 && (a_technique & rejected) == 0;
	}

	bool IsShadowTechnique(uint32_t a_technique)
	{
		using enum RE::BSUtilityShader::Flags;
		constexpr uint32_t rejected = static_cast<uint32_t>(AlphaTest) | static_cast<uint32_t>(LodLandscape) | static_cast<uint32_t>(RenderShadowmapPb) |
		                              static_cast<uint32_t>(DebugShadowSplit) | static_cast<uint32_t>(DebugColor) | static_cast<uint32_t>(RenderShadowmask) |
		                              static_cast<uint32_t>(RenderShadowmaskSpot) | static_cast<uint32_t>(RenderShadowmaskPb) | static_cast<uint32_t>(RenderShadowmaskDpb) |
		                              static_cast<uint32_t>(RenderBaseTexture) | static_cast<uint32_t>(TreeAnim) | static_cast<uint32_t>(LodObject) |
		                              static_cast<uint32_t>(LocalMapFogOfWar);
		return (a_technique & static_cast<uint32_t>(RenderShadowmap)) != 0 && (a_technique & rejected) == 0;
	}

	bool InvertRows(const std::array<std::array<double, 4>, 3>& a_rows, std::array<std::array<double, 3>, 3>& a_inverse)
	{
		const auto& m = a_rows;
		const double c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1];
		const double c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2];
		const double c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
		const double determinant = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
		if (!std::isfinite(determinant) || std::abs(determinant) < 1e-30)
			return false;
		const double inverse = 1.0 / determinant;
		a_inverse[0] = { c00 * inverse, (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * inverse, (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * inverse };
		a_inverse[1] = { c01 * inverse, (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * inverse, (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * inverse };
		a_inverse[2] = { c02 * inverse, (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * inverse, (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * inverse };
		return true;
	}

	int32_t FloorDiv(double a_value, double a_size)
	{
		return static_cast<int32_t>(std::floor(a_value / a_size));
	}

	RE::NiAVObject* FindSinkNode(RE::NiAVObject* a_root)
	{
		auto rootNode = a_root ? a_root->AsNode() : nullptr;
		if (!rootNode)
			return nullptr;
		static const RE::BSFixedString skeletonHolder{ "NPC" };
		static const RE::BSFixedString skeletonRoot{ "NPC Root [Root]" };
		for (const auto& child : rootNode->GetChildren()) {
			if (child && child->AsNode() && child->name == skeletonHolder)
				return child.get();
		}
		auto skeleton = rootNode->GetObjectByName(skeletonRoot);
		auto holder = skeleton ? skeleton->parent : nullptr;
		return holder && holder != rootNode && holder->parent == rootNode ? holder : nullptr;
	}
}

void SnowDeformation::SetupResources()
{
	auto device = globals::d3d::device;

	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = kTexels;
		desc.Height = kTexels;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = desc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;

		D3D11_TEXTURE2D_DESC activityDesc = desc;
		activityDesc.Width = kSlots;
		activityDesc.Height = kSlots;
		activityDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		for (uint32_t i = 0; i < kLevels; ++i) {
			auto& level = levels[i];
			level.cellSize = kCellSize * (i == 0 ? 1.0f : kCoarseScale);
			level.tileSize = level.cellSize * static_cast<float>(kTileTexels);
			level.fadeStart = kFadeStartTiles * level.tileSize;
			level.fadeEnd = kFadeEndTiles * level.tileSize;
			level.texture = new Texture2D(desc, i == 0 ? "SnowDeformation::Field" : "SnowDeformation::FieldCoarse");
			level.texture->CreateSRV(srvDesc);
			level.texture->CreateUAV(uavDesc);
			level.activityTexture = new Texture2D(activityDesc, i == 0 ? "SnowDeformation::Activity" : "SnowDeformation::ActivityCoarse");
			level.activityTexture->CreateSRV(srvDesc);
		}

		beforeTexture = new Texture2D(desc, "SnowDeformation::FieldBefore");
		beforeTexture->CreateSRV(srvDesc);
		beforeTexture->CreateUAV(uavDesc);
	}

	tileList = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<TileEntry>(kMaxTileEntries), kMaxTileEntries, "SnowDeformation::TileList");
	tileList->CreateSRV();

	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = kBlanketTexels;
		desc.Height = kBlanketTexels;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		blanketLandTexture = new Texture2D(desc, "SnowDeformation::BlanketLand");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		blanketLandTexture->CreateSRV(srvDesc);

		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		blanketTexture = new Texture2D(desc, "SnowDeformation::Blanket");
		srvDesc.Format = desc.Format;
		blanketTexture->CreateSRV(srvDesc);

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = desc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		blanketTexture->CreateUAV(uavDesc);

		const float zeros[4] = {};
		globals::d3d::context->ClearUnorderedAccessViewFloat(blanketTexture->uav.get(), zeros);

		constexpr size_t count = static_cast<size_t>(kBlanketTexels) * kBlanketTexels;
		blanketLand.assign(count, { 0.0f, -1.0f, 1.0f, 0.0f });
		blanketOwner.assign(count, { std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min() });
		blanketRetry.assign(count, 0);
		blanketCapFrame.assign(count, 0);
	}

	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = sizeof(float) * 2 * kMaxCandidates;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		probeBuffer = eastl::make_unique<Buffer>(desc, nullptr, "SnowDeformation::ProbeDepths");

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R32_FLOAT;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = 2 * kMaxCandidates;
		probeBuffer->CreateUAV(uavDesc);

		desc.Usage = D3D11_USAGE_STAGING;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		for (auto& staging : probeStaging) {
			DX::ThrowIfFailed(device->CreateBuffer(&desc, nullptr, staging.put()));
			Util::SetResourceName(staging.get(), "SnowDeformation::ProbeReadback");
		}
	}

	updateConstants = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<UpdateParams>(), "SnowDeformation::UpdateParams");
	drawConstants = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<DrawParams>(), "SnowDeformation::DrawParams");

	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, fieldSampler.put()));
	Util::SetResourceName(fieldSampler.get(), "SnowDeformation::FieldSampler");

	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearSampler.put()));
	Util::SetResourceName(linearSampler.get(), "SnowDeformation::LinearSampler");

	ClearField();
}

void SnowDeformation::ClearShaderCache()
{
	EndLandscapeDraw();
	updateCS = nullptr;
	copyCS = nullptr;
	probeCS = nullptr;
	blanketCS = nullptr;
	lightingHS = nullptr;
	lightingDS = nullptr;
	depthHS = nullptr;
	depthDS = nullptr;
	depthHSStock = nullptr;
	depthDSStock = nullptr;
	shaderCompileFailed = false;
	lightingLayouts.clear();
	depthLayouts.clear();
	decalShaders.clear();
	staticPixelLayouts.clear();
	staticShaders.clear();
	staticClassCS = nullptr;
	staticClassifiedCS = nullptr;
	staticSelectionCS = nullptr;
	staticCoverageEdgeCS = nullptr;
	staticLinksCS = nullptr;
	staticSummaryCS = nullptr;
	staticRawSummaryCS = nullptr;
	staticClassifiedShaders = {};
	staticClassifiedDisabled = false;
	staticValidationPending = false;
	staticPlaneCS = nullptr;
	staticEdgeCS = nullptr;
	staticContactCS = nullptr;
	staticRaiseCS = nullptr;
	staticFieldCS = nullptr;
	staticTileCS = nullptr;
	staticFailed = false;
	ResetStaticField();
	lightingRejected.clear();
	lightingLayoutSeen = false;
}

bool SnowDeformation::EnsureShaders()
{
	if (shaderCompileFailed)
		return false;
	const bool vr = globals::game::isVR;
	if (updateCS && copyCS && lightingHS && lightingDS && depthHS && depthDS && (!vr || (depthHSStock && depthDSStock)) && probeCS && blanketCS)
		return true;

	std::vector<std::pair<const char*, const char*>> lightingDefines;
	std::vector<std::pair<const char*, const char*>> depthDefines{ { "DEPTH_ONLY", "" } };
	if (vr) {
		lightingDefines.push_back({ "VR", "" });
		depthDefines.push_back({ "VR", "" });
	}
	std::vector<std::pair<const char*, const char*>> updateDefines;
	updateSkylighting = globals::features::skylighting.loaded;
	if (updateSkylighting)
		updateDefines.push_back({ "SKYLIGHTING", "" });
	if (globals::features::snowCover.loaded)
		updateDefines.push_back({ "SNOW_COVER", "" });

	if (!updateCS)
		updateCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationUpdateCS.hlsl", updateDefines, "cs_5_0")));
	if (!copyCS)
		copyCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationCopyCS.hlsl", {}, "cs_5_0")));
	if (!lightingHS)
		lightingHS.attach(static_cast<ID3D11HullShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationHS.hlsl", lightingDefines, "hs_5_0")));
	if (!lightingDS)
		lightingDS.attach(static_cast<ID3D11DomainShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationDS.hlsl", lightingDefines, "ds_5_0")));
	if (!depthHS)
		depthHS.attach(static_cast<ID3D11HullShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationHS.hlsl", depthDefines, "hs_5_0")));
	if (!depthDS)
		depthDS.attach(static_cast<ID3D11DomainShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationDS.hlsl", depthDefines, "ds_5_0")));
	if (vr) {
		auto stockDefines = depthDefines;
		stockDefines.push_back({ "SD_STOCK_DEPTH", "" });
		if (!depthHSStock)
			depthHSStock.attach(static_cast<ID3D11HullShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationHS.hlsl", stockDefines, "hs_5_0")));
		if (!depthDSStock)
			depthDSStock.attach(static_cast<ID3D11DomainShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationDS.hlsl", stockDefines, "ds_5_0")));
	}
	if (!probeCS)
		probeCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationProbeCS.hlsl", {}, "cs_5_0")));
	if (!blanketCS)
		blanketCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationBlanketCS.hlsl", updateDefines, "cs_5_0")));

	shaderCompileFailed = !(updateCS && copyCS && lightingHS && lightingDS && depthHS && depthDS && (!vr || (depthHSStock && depthDSStock)) && probeCS && blanketCS);
	if (shaderCompileFailed)
		logger::error("[SnowDeformation] Shader compilation failed, prints are disabled until the shader cache is cleared");
	return !shaderCompileFailed;
}

bool SnowDeformation::IsActiveContext() const
{
	if (!loaded || !settings.Enabled || !globals::shaderCache->IsEnabled())
		return false;
	auto player = globals::game::player;
	if (!player || !player->Is3DLoaded() || Util::IsInterior())
		return false;
	auto cell = player->GetParentCell();
	return cell && !cell->IsInteriorCell() && player->GetWorldspace();
}

bool SnowDeformation::IsSnowCoverActive() const
{
	const auto& snowCover = globals::features::snowCover;
	return settings.UseSnowCover && snowCover.loaded && snowCover.wsettings.EnableSnowCover && snowCover.views[6];
}

void SnowDeformation::ClearLevel(Level& a_level)
{
	if (a_level.texture) {
		const float zeros[4] = {};
		globals::d3d::context->ClearUnorderedAccessViewFloat(a_level.texture->uav.get(), zeros);
	}
	a_level.slots = {};
	a_level.windowValid = false;
	a_level.prevValid = false;
	a_level.anyActive = false;
	a_level.maxBound = 0.0f;
	a_level.activityDirty = true;
	++fieldSerial;
}

void SnowDeformation::ClearField()
{
	ResetStaticField();
	for (auto& level : levels)
		ClearLevel(level);
	windowValid = false;
	snapshotValid = false;
	lightingRejected.clear();
	for (auto& frame : probeFrames)
		frame.pending = false;
}

void SnowDeformation::TrackShapeMotion(const void* a_key, const RE::NiPoint3& a_position, bool a_contact, float& a_motionX, float& a_motionY)
{
	a_motionX = 0.0f;
	a_motionY = 0.0f;
	auto& tracked = shapeMotion[a_key];
	if (tracked.frame + 1 == gatherFrame) {
		const float dx = a_position.x - tracked.x;
		const float dy = a_position.y - tracked.y;
		const float limit = a_contact && tracked.contact ? kMaxContactMotion : kMaxActorMotion;
		if (dx * dx + dy * dy <= limit * limit) {
			a_motionX = dx;
			a_motionY = dy;
		}
	}
	tracked = { a_position.x, a_position.y, gatherFrame, a_contact };
}

void SnowDeformation::AppendActorStamps(RE::Actor* a_actor, const RE::NiPoint3& a_anchor, std::vector<Stamp>& a_stamps)
{
	if (!a_actor || a_stamps.size() >= (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps) || a_actor->IsOnMount())
		return;

	auto root = a_actor->Get3D(false);
	auto tes = globals::game::tes;
	if (!root || !tes)
		return;

	const RE::NiPoint3 position = a_actor->GetPosition();
	const float reach = static_cast<float>(kWindowTiles) * kTileSize;
	if (std::abs(position.x - a_anchor.x) > reach || std::abs(position.y - a_anchor.y) > reach)
		return;

	const bool routeStatic = staticGatherReady.load(std::memory_order_relaxed);
	float landZ = 0.0f;
	const bool hasRootLand = tes->GetLandHeight(position, landZ) && std::isfinite(landZ);
	if (!hasRootLand) {
		actorNoRootLand.fetch_add(1, std::memory_order_relaxed);
		if (!routeStatic)
			return;
	}

	const float heading = a_actor->GetAngleZ();
	const float forwardX = std::sin(heading);
	const float forwardY = std::cos(heading);

	bool oriented = false;
	if (auto race = a_actor->GetRace()) {
		auto cached = bootedRaces.find(race->GetFormID());
		if (cached == bootedRaces.end())
			cached = bootedRaces.emplace(race->GetFormID(), race->HasKeywordString("ActorTypeNPC")).first;
		oriented = cached->second;
	}

	const float depth = std::clamp(settings.Depth, 1.0f, 20.0f);
	const float rim = depth * kRimHeight;

	if (auto equipped = a_actor->GetEquippedObject(true); hasRootLand && equipped && equipped->GetFormType() == RE::FormType::Light && !a_actor->IsDead()) {
		Stamp torch{};
		torch.x = position.x;
		torch.y = position.y;
		torch.radius = kTorchRadius;
		torch.depth = kHeatMelt * kTorchScale;
		torch.rim = -std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight) * kHeatDepthScale;
		torch.vanillaSnow = IsVanillaSnow(tes->GetLandMaterialType(position)) ? 1.0f : 0.0f;
		torch.landZ = landZ;
		torch.normalZ = LandNormalZ(tes, position, landZ);
		torch.kind = kKindMelt;
		a_stamps.push_back(torch);
		if (a_stamps.size() >= (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps))
			return;
	}

	const size_t firstStamp = a_stamps.size();
	const RE::FormID owner = a_actor->GetFormID();
	float applied = 0.0f;
	if (const auto sunk = actorSinks.find(owner); sunk != actorSinks.end() && sunk->second.applied)
		applied = sunk->second.sink;

	auto makeStamp = [&](const RE::NiPoint3& a_centre, float a_radius, float a_landZ, float a_motionX, float a_motionY, bool a_boot, float a_halfWidth = 0.0f, float a_forwardX = 1.0f, float a_forwardY = 0.0f, float a_supportZ = 0.0f, bool a_staticOnly = false, bool a_staticContact = false) {
		Stamp stamp{};
		stamp.x = a_centre.x;
		stamp.y = a_centre.y;
		stamp.radius = a_radius;
		stamp.depth = depth;
		stamp.rim = rim;
		if (a_halfWidth > 0.0f) {
			stamp.halfWidth = a_halfWidth;
			stamp.forwardX = a_forwardX;
			stamp.forwardY = a_forwardY;
		}
		// Keep the original stylized boot profile only for near-round foot shapes.
		if (a_boot && (a_halfWidth <= 0.0f || a_radius <= a_halfWidth * 1.25f)) {
			stamp.forwardX = forwardX;
			stamp.forwardY = forwardY;
			stamp.radius *= kFootLength;
			stamp.halfWidth = stamp.radius * kFootAspect;
		}
		stamp.motionX = a_motionX;
		stamp.motionY = a_motionY;
		if (!a_staticOnly) {
			stamp.vanillaSnow = IsVanillaSnow(tes->GetLandMaterialType(a_centre)) ? 1.0f : 0.0f;
			if (stamp.vanillaSnow == 0.0f)
				stamp.ground = GroundKind(tes, a_centre);
			if (settings.SoftGround && stamp.ground == 0 && stamp.vanillaSnow == 0.0f && !IsSnowCoverActive())
				return;
			stamp.normalZ = LandNormalZ(tes, a_centre, a_landZ);
		}
		stamp.landZ = a_landZ;
		stamp.owner = owner;
		stamp.supportZ = a_supportZ;
		stamp.staticContact = a_staticContact;
		stamp.staticOnly = a_staticOnly;
		a_stamps.push_back(stamp);
	};

	const float wadeHeight = std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	auto makeWade = [&](const ShapeSegment& a_segment, float a_landZ, const void* a_key, const ActorFootprint* a_convex) {
		const float top = a_landZ + wadeHeight;
		const float lowBottom = a_segment.low.z - a_segment.radius;
		if (lowBottom > top - kWadeMinDepth)
			return;

		RE::NiPoint3 end = a_segment.high;
		if (a_segment.high.z - a_segment.radius > top) {
			const float t = (top - lowBottom) / std::max(a_segment.high.z - a_segment.low.z, 1e-3f);
			end = a_segment.low + (a_segment.high - a_segment.low) * std::clamp(t, 0.0f, 1.0f);
		}
		const float width = a_segment.radius;
		const float spanX = end.x - a_segment.low.x;
		const float spanY = end.y - a_segment.low.y;
		const float span = std::sqrt(spanX * spanX + spanY * spanY);
		const RE::NiPoint3 centre = a_convex ? a_convex->centre : RE::NiPoint3(a_segment.low.x + spanX * 0.5f, a_segment.low.y + spanY * 0.5f, a_segment.low.z);

		float motionX = 0.0f;
		float motionY = 0.0f;
		TrackShapeMotion(a_key, centre, true, motionX, motionY);

		Stamp stamp{};
		stamp.x = centre.x;
		stamp.y = centre.y;
		stamp.radius = span * 0.5f + width;
		if (a_convex) {
			stamp.radius = a_convex->halfLength;
			stamp.halfWidth = a_convex->halfWidth;
			stamp.forwardX = a_convex->forwardX;
			stamp.forwardY = a_convex->forwardY;
		} else if (span > 1e-3f) {
			stamp.forwardX = spanX / span;
			stamp.forwardY = spanY / span;
			stamp.halfWidth = width;
		}
		stamp.clearance = std::max(lowBottom - a_landZ, 0.0f);
		stamp.rim = rim * std::clamp(1.0f - stamp.clearance / wadeHeight, 0.0f, 1.0f);
		stamp.motionX = motionX;
		stamp.motionY = motionY;
		stamp.vanillaSnow = IsVanillaSnow(tes->GetLandMaterialType(centre)) ? 1.0f : 0.0f;
		stamp.landZ = a_landZ;
		stamp.normalZ = LandNormalZ(tes, centre, a_landZ);
		stamp.owner = owner;
		stamp.kind = kKindWade;
		a_stamps.push_back(stamp);
	};

	contactScratch.clear();
	double bodyOffset = 0.0;
	uint32_t bodyCount = 0;
	for (const auto& shape : ActorCollisions(a_actor, root)) {
		auto a_object = shape.object.get();
		RE::NiPoint3 centre;
		float radius = 0.0f;
		if (!ActorShapeBound(a_object, centre, radius)) {
			actorUnsupportedShapes.fetch_add(1, std::memory_order_relaxed);
			continue;
		}
		contactScratch.push_back({ a_object, centre, radius, a_object });

		if (applied > 0.0f) {
			if (auto body = a_object->body ? a_object->body->AsBhkRigidBody() : nullptr) {
				RE::hkVector4 origin;
				body->GetPosition(origin);
				float originValues[4];
				_mm_storeu_ps(originValues, origin.quad);
				bodyOffset += originValues[2] * RE::bhkWorld::GetWorldScaleInverse() - shape.owner->world.translate.z;
				++bodyCount;
			}
		}
	}

	const float lift = bodyCount > 0 && std::abs(bodyOffset / bodyCount) < 0.5 * applied ? applied : 0.0f;
	const float shapeReach = std::max(kFootReach, wadeHeight + kWadeReachMargin);
	const bool booted = oriented && !a_actor->IsDead() && !a_actor->IsInRagdollState();
	if (contactScratch.empty())
		actorNoShapes.fetch_add(1, std::memory_order_relaxed);
	for (const auto& contact : contactScratch) {
		if (a_stamps.size() >= (routeStatic ? kMaxCandidates : kMaxStamps) || a_stamps.size() - firstStamp >= (routeStatic ? kMaxStampsPerActor * 4 : kMaxStampsPerActor))
			break;

		ShapeFrame contactFrame;
		if (!LoadShapeFrame(contact.object, contactFrame) || (contactFrame.shape->type != RE::hkpShapeType::kCapsule && !ConvexActorShape(contactFrame.shape))) {
			actorUnsupportedShapes.fetch_add(1, std::memory_order_relaxed);
			continue;
		}
		float shapeBottom, shapeTop;
		if (!ProjectionRange(contactFrame, 0, 0, 1, shapeBottom, shapeTop)) {
			actorUnsupportedShapes.fetch_add(1, std::memory_order_relaxed);
			continue;
		}
		const float bottom = shapeBottom + lift;
		PackedFloat4 capsuleA{}, capsuleB{}, staticMotion{}, previousCapsuleA{}, previousCapsuleB{};
		StaticConvexData convex{};
		if (routeStatic) {
			const auto& shapeFrame = contactFrame;
			if (shapeFrame.shape->type == RE::hkpShapeType::kCapsule || shapeFrame.shape->type == RE::hkpShapeType::kSphere) {
				RE::NiPoint3 a{}, b{};
				float radius = 0.0f;
				if (shapeFrame.shape->type == RE::hkpShapeType::kCapsule) {
					const auto* capsule = static_cast<const RE::hkpCapsuleShape*>(shapeFrame.shape);
					a = shapeFrame.ToWorld(capsule->vertexA);
					b = shapeFrame.ToWorld(capsule->vertexB);
					radius = capsule->radius * shapeFrame.scale;
				} else {
					float x0, x1, y0, y1, z0, z1;
					if (ProjectionRange(shapeFrame, 1, 0, 0, x0, x1) && ProjectionRange(shapeFrame, 0, 1, 0, y0, y1) && ProjectionRange(shapeFrame, 0, 0, 1, z0, z1)) {
						a = b = RE::NiPoint3((x0+x1)*0.5f, (y0+y1)*0.5f, (z0+z1)*0.5f);
						radius = (z1-z0)*0.5f;
					}
				}
				if (IsFinite(a) && IsFinite(b) && std::isfinite(radius) && radius > 0.0f && radius <= 128.0f) {
					capsuleA = { a.x, a.y, a.z + lift, radius };
					capsuleB = { b.x, b.y, b.z + lift, booted && IsFootCollision(contact.object) ? 1.0f : 0.0f };
					const auto old = staticShapeHistory.find(contact.key);
					if (old != staticShapeHistory.end() && old->second.owner == owner && old->second.shape == shapeFrame.shape && old->second.frame + 1 == gatherFrame && std::abs(old->second.a.w - radius) < 0.01f) {
						const RE::NiPoint3 da(capsuleA.x - old->second.a.x, capsuleA.y - old->second.a.y, capsuleA.z - old->second.a.z);
						const RE::NiPoint3 db(capsuleB.x - old->second.b.x, capsuleB.y - old->second.b.y, capsuleB.z - old->second.b.z);
						const RE::NiPoint3 zero(0.0f, 0.0f, 0.0f);
						if (da.GetSquaredDistance(zero) <= kMaxContactMotion * kMaxContactMotion && db.GetSquaredDistance(zero) <= kMaxContactMotion * kMaxContactMotion) {
							previousCapsuleA = old->second.a;
							previousCapsuleB = old->second.b;
							// w=1 is a genuinely rigid translation; w=2 requests
							// individually validated rotational samples on the GPU.
							staticMotion = { da.x, da.y, da.z, da.GetSquaredDistance(db) <= 1e-4f ? 1.0f : 2.0f };
						}
					}
					staticShapeHistory[contact.key] = { capsuleA, capsuleB, owner, gatherFrame, shapeFrame.shape };
				}
			} else if (shapeFrame.shape && ConvexActorShape(shapeFrame.shape)) {
				const auto previous=staticConvexHistory.find(contact.key);
				const bool consecutive=previous!=staticConvexHistory.end() && previous->second.owner==owner && previous->second.shape==shapeFrame.shape && previous->second.frame+1==gatherFrame;
				const bool sampled=consecutive || BuildConvexSupport(shapeFrame,convex.points);
				if (sampled) {
					if (consecutive) convex.points=previous->second.data.points;
					convex.origin={shapeFrame.origin[0]*shapeFrame.scale,shapeFrame.origin[1]*shapeFrame.scale,shapeFrame.origin[2]*shapeFrame.scale+lift,static_cast<float>(kConvexSupportSamples)};
					convex.rotation=ConvexRotation(shapeFrame);
					if (consecutive) {
						const auto& old=previous->second.data.origin;
						const float dx=convex.origin.x-old.x,dy=convex.origin.y-old.y,dz=convex.origin.z-old.z;
						if (dx*dx+dy*dy+dz*dz<=kMaxContactMotion*kMaxContactMotion) {
							convex.previousOrigin=old;
							convex.previousRotation=previous->second.data.rotation;
						}
					}
					if (std::isfinite(convex.origin.x)&&std::isfinite(convex.origin.y)&&std::isfinite(convex.origin.z)&&std::isfinite(convex.rotation.x)&&std::isfinite(convex.rotation.y)&&std::isfinite(convex.rotation.z)&&std::isfinite(convex.rotation.w))
						staticConvexHistory[contact.key]={convex,owner,gatherFrame,shapeFrame.shape};
					else convex={};
				}
			}
		}
		const auto attachStaticShape = [&](size_t before) {
			if (a_stamps.size() == before || !routeStatic)
				return;
			auto& stamp = a_stamps.back();
			stamp.capsuleA = capsuleA;
			stamp.capsuleB = capsuleB;
			stamp.staticMotion = staticMotion;
			stamp.previousCapsuleA = previousCapsuleA;
			stamp.previousCapsuleB = previousCapsuleB;
			stamp.convex = convex;
		};
		ActorFootprint footprint{};
		const auto projection = ProjectActorContact(tes, contact.object, lift, position.z + shapeReach, footprint);
		const bool pressed = projection == ContactProjection::Pressed;
		if (projection == ContactProjection::Unsupported) {
			actorUnsupportedShapes.fetch_add(1, std::memory_order_relaxed);
			// Keep a valid GPU shape candidate, but do not synthesize a spherical landscape print.
		}
		float motionX = 0.0f;
		float motionY = 0.0f;
		const auto previous = shapeMotion.find(contact.key);
		const bool wasPressed = previous != shapeMotion.end() && previous->second.frame + 1 == gatherFrame && previous->second.contact;
		TrackShapeMotion(contact.key, pressed ? footprint.centre : contact.centre, pressed, motionX, motionY);
		// Do not sweep between an airborne centre and a newly grounded contact point.
		if (!wasPressed)
			motionX = motionY = 0.0f;
		const void* wadeKey = static_cast<const std::byte*>(contact.key) + 1;

		if (pressed) {
			const size_t before = a_stamps.size();
			makeStamp(footprint.centre, footprint.halfLength, footprint.landZ, motionX, motionY, booted && IsFootCollision(contact.object), footprint.halfWidth, footprint.forwardX, footprint.forwardY, footprint.supportZ, false, routeStatic);
			attachStaticShape(before);
			if (a_stamps.size() > before)
				actorProjectedContacts.fetch_add(1, std::memory_order_relaxed);
			continue;
		}

		// Keep the existing deep-snow wading segment path and its separate motion history.
		float shapeLandZ = 0.0f;
		ShapeSegment segment;
		const bool isCapsule = contactFrame.shape->type == RE::hkpShapeType::kCapsule;
		const bool orientedConvex = !isCapsule && projection != ContactProjection::Unsupported && footprint.halfLength > 0.0f && footprint.halfWidth > 0.0f;
		const RE::NiPoint3 wadeCentre = orientedConvex ? footprint.centre : contact.centre;
		if (projection != ContactProjection::Unsupported && wadeHeight > 0.0f && bottom <= position.z + shapeReach && tes->GetLandHeight(wadeCentre, shapeLandZ) && std::isfinite(shapeLandZ) && bottom >= shapeLandZ - kBelowGroundLimit && (isCapsule || orientedConvex) && GetShapeSegment(contact.object, wadeCentre, segment)) {
			segment.low.z += lift;
			segment.high.z += lift;
			if (orientedConvex) {
				segment.low = segment.high = RE::NiPoint3(wadeCentre.x, wadeCentre.y, bottom + segment.radius);
			}
			const size_t beforeWade = a_stamps.size();
			makeWade(segment, shapeLandZ, wadeKey, orientedConvex ? &footprint : nullptr);
			if (a_stamps.size() > beforeWade) {
				a_stamps.back().staticContact = routeStatic;
				a_stamps.back().supportZ = segment.low.z - segment.radius;
				attachStaticShape(beforeWade);
				actorWadeContacts.fetch_add(1, std::memory_order_relaxed);
				continue;
			}
		}
		if (routeStatic && bottom <= position.z + shapeReach && (capsuleA.w > 0.0f || convex.origin.w > 0.0f)) {
			const auto& frame = contactFrame;
			RE::NiPoint3 support = contact.centre;
			float radius = contact.radius;
			support.z = bottom;
			{
				if (frame.shape->type == RE::hkpShapeType::kCapsule) {
					const auto* capsule = static_cast<const RE::hkpCapsuleShape*>(frame.shape);
					const auto a = frame.ToWorld(capsule->vertexA);
					const auto b = frame.ToWorld(capsule->vertexB);
					radius = capsule->radius * frame.scale;
					support = a.z <= b.z ? a : b;
					support.z += lift - radius;
				} else if (ConvexActorShape(frame.shape)) {
					if (footprint.halfLength > 0.0f && footprint.halfWidth > 0.0f) {
						support = footprint.centre;
						support.z = footprint.supportZ;
						radius = footprint.halfLength;
					} else {
						float lowZ, highZ;
						if (ProjectionRange(frame, 0, 0, 1, lowZ, highZ))
							support.z = lowZ + lift;
					}
				}
			}
			// Only the captured surface decides whether a static contact exists. Terrain is not a prerequisite.
			if (IsFinite(support) && radius > 0.0f && radius <= 128.0f) {
				const bool elliptical = frame.shape && frame.shape->type != RE::hkpShapeType::kCapsule && footprint.halfWidth > 0.0f;
				const size_t before = a_stamps.size();
				makeStamp(support, radius, support.z, 0.0f, 0.0f, booted && IsFootCollision(contact.object), elliptical ? footprint.halfWidth : 0.0f, footprint.forwardX, footprint.forwardY, support.z, true, true);
				attachStaticShape(before);
				if (a_stamps.size() > before)
					actorStaticCandidates.fetch_add(1, std::memory_order_relaxed);
				continue;
			}
		}
	}

}

const std::vector<SnowDeformation::CachedShape>& SnowDeformation::ActorCollisions(RE::Actor* a_actor, RE::NiAVObject* a_root)
{
	auto& entry = actorShapes[a_actor->GetFormID()];
	const bool ragdoll = a_actor->IsInRagdollState();
	bool rebuild = entry.root.get() != a_root || entry.ragdoll != ragdoll || dirtyScratch.contains(a_actor->GetFormID());
	if (!rebuild && gatherFrame >= entry.audit) {
		// 3D can be available before the ragdoll collision objects are attached.
		// An empty cache must not remain empty forever.
		rebuild = entry.shapes.empty();
		for (const auto& shape : entry.shapes) {
			RE::NiAVObject* owner = shape.owner.get();
			if (owner->collisionObject.get() != shape.object.get()) {
				rebuild = true;
				break;
			}
			uint32_t depth = 0;
			while (owner && owner != a_root && depth++ < 256)
				owner = owner->parent;
			if (owner != a_root) {
				rebuild = true;
				break;
			}
		}
		entry.audit = gatherFrame + kShapeAuditFrames + (a_actor->GetFormID() % 17);
	}
	if (rebuild) {
		entry.shapes.clear();
		entry.root.reset(a_root);
		entry.ragdoll = ragdoll;
		entry.audit = gatherFrame + kShapeAuditFrames + (a_actor->GetFormID() % 17);
		Util::TraverseCollision(a_root, [&](RE::bhkNiCollisionObject* a_object) -> RE::BSVisit::BSVisitControl {
			if (a_object->sceneObject && a_object->AsBhkBlendCollisionObject())
				entry.shapes.push_back({ RE::NiPointer<RE::bhkNiCollisionObject>(a_object), RE::NiPointer<RE::NiAVObject>(a_object->sceneObject) });
			return RE::BSVisit::BSVisitControl::kContinue;
		});
	}
	entry.seen = gatherFrame;
	return entry.shapes;
}

RE::BSEventNotifyControl SnowDeformation::EquipSink::ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*)
{
	if (a_event && a_event->actor) {
		auto& singleton = globals::features::snowDeformation;
		std::scoped_lock lock(singleton.dirtyLock);
		if (singleton.dirtyActors.size() < 4096)
			singleton.dirtyActors.insert(a_event->actor->GetFormID());
	}
	return RE::BSEventNotifyControl::kContinue;
}

void SnowDeformation::GatherStamps()
{
	if (loadClearMotion.exchange(false, std::memory_order_relaxed)) {
		shapeMotion.clear();
		staticShapeHistory.clear();
		staticConvexHistory.clear();
		actorShapes.clear();
		RestoreActorSinks();
		ClearMoverSlow();
		floatedObjects.clear();
	}
	if (!gatherEnabled.load(std::memory_order_relaxed)) {
		shapeMotion.clear();
		staticShapeHistory.clear();
		staticConvexHistory.clear();
		actorShapes.clear();
		RestoreActorSinks();
		ClearMoverSlow();
		std::scoped_lock lock(stampLock);
		pendingStamps.clear();
		measuredSinks.clear();
		measuredDepth.clear();
		measuredBlanket.clear();
		floatedObjects.clear();
		return;
	}

	++gatherFrame;
	std::erase_if(staticShapeHistory, [this](const auto& entry) { return entry.second.frame + kMotionForgetFrames < gatherFrame; });
	std::erase_if(staticConvexHistory, [this](const auto& entry) { return entry.second.frame + kMotionForgetFrames < gatherFrame; });
	for (auto it = shapeMotion.begin(); it != shapeMotion.end();)
		it = (it->second.frame + kMotionForgetFrames < gatherFrame) ? shapeMotion.erase(it) : std::next(it);
	{
		std::scoped_lock lock(dirtyLock);
		dirtyScratch.swap(dirtyActors);
		dirtyActors.clear();
	}

	gatherStamps.clear();
	gatherObjectSamples.clear();
	std::vector<RE::ActorPtr> actors;
	auto player = globals::game::player;
	if (player && player->Is3DLoaded()) {
		const RE::NiPoint3 anchor = player->GetPosition();
		AppendImpactStamps(gatherStamps);
		if (auto handle = player->GetHandle().get())
			actors.push_back(handle);
		RE::ActorPtr mount;
		if (player->IsOnMount() && player->GetMount(mount) && mount && mount->Is3DLoaded())
			actors.push_back(mount);
		const size_t fixedActors = actors.size();

		if (settings.IncludeNPCs) {
			if (auto lists = RE::ProcessLists::GetSingleton()) {
				for (auto& handle : lists->highActorHandles) {
					auto actor = handle.get();
					if (actor && actor.get() != player && actor != mount && actor->Is3DLoaded() && !IsGhost(actor.get()))
						actors.push_back(actor);
				}
			}
			std::sort(actors.begin() + fixedActors, actors.end(), [&anchor](const RE::ActorPtr& a_lhs, const RE::ActorPtr& a_rhs) {
				return anchor.GetSquaredDistance(a_lhs->GetPosition()) < anchor.GetSquaredDistance(a_rhs->GetPosition());
			});
		}

		for (const auto& actor : actors) {
			AppendActorStamps(actor.get(), anchor, gatherStamps);
			if (gatherStamps.size() >= (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps))
				break;
		}
		if (settings.IncludeObjects)
			AppendObjectStamps(gatherStamps);
		if (settings.IncludeHands && globals::game::isVR)
			AppendHandStamps(gatherStamps);
		AppendHeatStamps(gatherStamps);
	}
	UpdateActorSinks(actors);
	UpdateMoverSlow(actors);
	MeasureBlanket();
	dirtyScratch.clear();
	for (auto it = actorShapes.begin(); it != actorShapes.end();)
		it = it->second.seen != gatherFrame ? actorShapes.erase(it) : std::next(it);

	std::scoped_lock lock(stampLock);
	pendingStamps.swap(gatherStamps);
	objectSamples.swap(gatherObjectSamples);
}

void SnowDeformation::MeasureBlanket()
{
	{
		std::scoped_lock lock(stampLock);
		blanketScratch.swap(blanketRequests);
		blanketRequests.clear();
	}
	auto tes = globals::game::tes;
	if (blanketScratch.empty() || !tes)
		return;

	const float height = std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	std::vector<BlanketResult> results;
	results.reserve(blanketScratch.size());
	for (const auto& request : blanketScratch) {
		BlanketResult result{};
		result.x = request.x;
		result.y = request.y;
		const RE::NiPoint3 centre((static_cast<float>(request.x) + 0.5f) * kBlanketCell, (static_cast<float>(request.y) + 0.5f) * kBlanketCell, 0.0f);
		float landZ = request.landZ;
		bool landValid = !request.wantLand;
		if (request.wantLand) {
			result.hasLand = true;
			if (tes->GetLandHeight(centre, landZ) && std::isfinite(landZ)) {
				result.landZ = landZ;
				result.snow = IsVanillaSnow(tes->GetLandMaterialType(centre)) ? 1.0f : 0.0f;
				landValid = true;
			}
		}
		if (request.wantCap && landValid) {
			result.hasCap = true;
			result.cap = height > 0.0f ? MeshCap(tes, centre.x, centre.y, landZ, height) : 1.0f;
		}
		results.push_back(result);
	}
	blanketScratch.clear();

	std::scoped_lock lock(stampLock);
	if (blanketResults.size() < 4 * (kBlanketLandBudget + kCapRaysPerFrame))
		blanketResults.insert(blanketResults.end(), results.begin(), results.end());
}

float SnowDeformation::FloatRestHeight(const Contact& a_contact, float a_blanket, float a_depression) const
{
	const float pressure = SnowDeformationMath::ContactPressure(a_contact.weight, a_contact.area > 0.0f ? a_contact.area : SnowDeformationMath::CircleFootprint(a_contact.radius));
	return SnowDeformationMath::RestHeight(a_blanket, a_depression, SnowDeformationMath::WeightScale(pressure, kLightPressure, kHeavyPressure));
}

uint8_t SnowDeformation::ApplySnowPhysics(const Contact& a_contact, float a_bottom, float a_landZ, float a_blanket, float a_depression, RE::FormID a_ref)
{
	auto rigid = a_contact.object && a_contact.object->body ? a_contact.object->body->AsBhkRigidBody() : nullptr;
	auto body = rigid ? skyrim_cast<RE::hkpRigidBody*>(rigid->referencedObject.get()) : nullptr;
	if (!body) {
		floatedObjects.erase(a_ref);
		return 0;
	}
	if (!IsDynamicMotion(body->motion.type.get())) {
		floatedObjects.erase(a_ref);
		return 1;
	}

	float linear[4];
	float angular[4];
	_mm_storeu_ps(linear, body->motion.linearVelocity.quad);
	_mm_storeu_ps(angular, body->motion.angularVelocity.quad);

	const float speedSquared = linear[0] * linear[0] + linear[1] * linear[1] + linear[2] * linear[2] + angular[0] * angular[0] + angular[1] * angular[1] + angular[2] * angular[2];
	const float surface = a_landZ + a_blanket;
	bool changed = false;
	if (settings.SnowDrag) {
		const float submerged = SnowDeformationMath::SubmergedFraction(a_bottom, surface, 2.0f * a_contact.radius);
		const float strength = std::clamp(settings.SnowDragStrength, 0.0f, kMaxDragStrength);
		const float dt = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, kMaxDeltaTime);
		if (submerged > 0.0f && speedSquared > kRestSpeedSquared) {
			const float linearFactor = SnowDeformationMath::DragFactor(strength, submerged, dt);
			const float angularFactor = SnowDeformationMath::DragFactor(strength * kRollDragScale, submerged, dt);
			for (size_t i = 0; i < 3; ++i) {
				linear[i] *= linearFactor;
				angular[i] *= angularFactor;
			}
			changed = true;
		}
	}
	const float floorHeight = settings.DensityFloor && a_blanket > 0.0f ? FloatRestHeight(a_contact, a_blanket, a_depression) : 0.0f;
	const float rest = a_landZ + floorHeight;
	if (settings.DensityFloor && floorHeight > kFloorMinHeight && rest - a_bottom > kFloorTolerance) {
		const float scale = RE::bhkWorld::GetWorldScaleInverse();
		const float rise = SnowDeformationMath::FloorRiseSpeed(rest - a_bottom, kFloorSpring, kFloorMaxRise);
		if (linear[2] * scale < rise) {
			linear[2] = rise / scale;
			floatedObjects.insert(a_ref);
			changed = true;
		}
	} else if (SnowDeformationMath::ReleasesFloat(floatedObjects.contains(a_ref), a_bottom, rest, kFloorDropMargin)) {
		floatedObjects.erase(a_ref);
		changed = true;
	}
	if (!changed)
		return 2;

	rigid->SetLinearVelocity(RE::hkVector4{ linear[0], linear[1], linear[2], 0.0f });
	rigid->SetAngularVelocity(RE::hkVector4{ angular[0], angular[1], angular[2], 0.0f });
	physicsBodies.fetch_add(1, std::memory_order_relaxed);
	return 3;
}

void SnowDeformation::AppendObjectStamps(std::vector<Stamp>& a_stamps)
{
	auto tes = globals::game::tes;
	auto player = globals::game::player;
	if (!tes || !player || a_stamps.size() >= (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps))
		return;

	if (objectScanFrame == 0 || gatherFrame - objectScanFrame >= kObjectScanFrames) {
		objectScanFrame = gatherFrame;
		const RE::NiPoint3 anchor = player->GetPosition();
		std::vector<std::pair<float, RE::ObjectRefHandle>> found;
		std::unordered_set<RE::FormID> inRange;
		tes->ForEachReferenceInRange(player, kObjectReach, [&](RE::TESObjectREFR* a_ref) {
			if (found.size() >= kMaxObjectRefs)
				return RE::BSContainer::ForEachResult::kStop;
			if (a_ref && !a_ref->As<RE::Actor>() && a_ref->Is3DLoaded() && !a_ref->IsDisabled() && !a_ref->IsMarkedForDeletion() && LeavesAMark(a_ref)) {
				found.emplace_back(anchor.GetSquaredDistance(a_ref->GetPosition()), a_ref->CreateRefHandle());
				inRange.insert(a_ref->GetFormID());
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		std::sort(found.begin(), found.end(), [](const auto& a_lhs, const auto& a_rhs) { return a_lhs.first < a_rhs.first; });
		std::erase_if(floatedObjects, [&](RE::FormID a_id) { return !inRange.contains(a_id); });
		objectRefs.clear();
		for (const auto& entry : found)
			objectRefs.push_back(entry.second);
	}

	const float depth = std::clamp(settings.Depth, 1.0f, 20.0f);
	const float rim = depth * kRimHeight;
	const float carve = std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	for (const auto& handle : objectRefs) {
		if (a_stamps.size() >= (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps))
			break;
		auto ref = handle.get();
		auto root = ref && ref->Is3DLoaded() ? ref->Get3D() : nullptr;
		if (!root)
			continue;

		const float weight = ref->GetWeight();
		contactScratch.clear();
		RE::bhkNiCollisionObject* anyCollision = nullptr;
		Util::TraverseCollision(root, [&](RE::bhkNiCollisionObject* a_object) -> RE::BSVisit::BSVisitControl {
			if (!anyCollision && a_object->body)
				anyCollision = a_object;
			RE::NiPoint3 centre;
			float radius = 0.0f;
			if (Util::GetShapeBound(a_object, centre, radius) && radius > 0.1f && radius <= 128.0f)
				contactScratch.push_back({ a_object, centre, radius, a_object, weight, ShapeFootprintArea(a_object) });
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		if (contactScratch.empty()) {
			const auto& bound = root->worldBound;
			if (!(bound.radius > 0.1f) || bound.radius > 128.0f)
				continue;
			contactScratch.push_back({ root, bound.center, bound.radius, anyCollision, weight, SnowDeformationMath::CircleFootprint(bound.radius) });
		}
		std::sort(contactScratch.begin(), contactScratch.end(), [](const Contact& a_lhs, const Contact& a_rhs) { return a_lhs.radius > a_rhs.radius; });
		if (contactScratch.size() > kMaxObjectShapes)
			contactScratch.resize(kMaxObjectShapes);

		float bottom = contactScratch[0].centre.z - contactScratch[0].radius;
		for (const auto& contact : contactScratch)
			bottom = std::min(bottom, contact.centre.z - contact.radius);
		const RE::NiPoint3 probe = contactScratch[0].centre;
		float landZ = 0.0f;
		if (!tes->GetLandHeight(probe, landZ))
			continue;
		const float drop = bottom - landZ;
		const float pressReach = std::max(kGroundClearance, carve);
		const RE::FormID refID = ref->GetFormID();
		const bool floated = floatedObjects.contains(refID);
		if ((!floated && drop > pressReach) || drop < -(carve + kBelowGroundLimit))
			continue;
		const float impactScale = SnowDeformationMath::ImpactDepthScale(DownwardSpeed(contactScratch.front().object), kImpactReferenceSpeed, kMaxImpactScale);
		const float pressFactor = SnowDeformationMath::ObjectPressFactor(drop, pressReach) * impactScale;

		const bool floatCandidate = settings.DensityFloor && FloatRestHeight(contactScratch.front(), carve, 0.0f) > kFloorMinHeight;
		const bool measureSnow = SnowDeformationMath::ProbesSnow(gatherOnUpdate, carve, settings.SnowDrag, floatCandidate);
		float blanket = 0.0f;
		float depression = 0.0f;
		bool noSnow = false;
		if (measureSnow) {
			std::scoped_lock lock(stampLock);
			const auto sample = measuredBlanket.find(refID);
			const bool sampled = sample != measuredBlanket.end();
			blanket = SnowDeformationMath::MeasuredBlanket(sampled, sampled ? sample->second.frame : 0, gatherFrame, kBlanketSampleFrames, sampled ? sample->second.raise : 0.0f, carve);
			if (const auto found = measuredDepth.find(refID); floatCandidate && found != measuredDepth.end())
				depression = std::clamp(found->second, 0.0f, blanket);
			noSnow = floatCandidate && blanket <= 0.0f;
		}
		const bool physicsActive = blanket > 0.0f;
		const bool floating = physicsActive && floatCandidate && FloatRestHeight(contactScratch.front(), blanket, depression) > kFloorMinHeight;
		uint8_t physicsState = 0;
		if (SnowDeformationMath::RunsSnowPhysics(blanket, floated) && (settings.SnowDrag || settings.DensityFloor || floated))
			physicsState = ApplySnowPhysics(contactScratch.front(), bottom, landZ, blanket, depression, refID);

		const float normalZ = LandNormalZ(tes, probe, landZ);
		const float vanillaSnow = IsVanillaSnow(tes->GetLandMaterialType(probe)) ? 1.0f : 0.0f;
		if (measureSnow && a_stamps.size() < (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps)) {
			const auto& front = contactScratch.front();
			Stamp stamp{};
			stamp.x = front.centre.x;
			stamp.y = front.centre.y;
			stamp.radius = std::min(front.radius, kProbeMaxRadius);
			stamp.kind = kKindProbe;
			stamp.owner = refID;
			stamp.vanillaSnow = vanillaSnow;
			stamp.landZ = landZ;
			stamp.normalZ = normalZ;
			a_stamps.push_back(stamp);
		}
		for (const auto& contact : contactScratch) {
			if (a_stamps.size() >= (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps))
				break;
			const float area = contact.area > 0.0f ? contact.area : SnowDeformationMath::CircleFootprint(contact.radius);
			const float pressure = SnowDeformationMath::ContactPressure(contact.weight, area);
			const float weightScale = settings.WeightResponse ? SnowDeformationMath::WeightScale(pressure, kLightPressure, kHeavyPressure) : 1.0f;
			if (gatherObjectSamples.size() < kMaxObjectSamples)
				gatherObjectSamples.push_back({ ref->GetDisplayFullName(), contact.weight, contact.radius, area, pressure, weightScale, drop, physicsState, depression, impactScale });
			const uint8_t ground = vanillaSnow == 0.0f && contact.centre.z - contact.radius - landZ <= kGroundClearance && contact.centre.z - contact.radius - landZ >= -kBelowGroundLimit ? GroundKind(tes, contact.centre) : 0;
			if (!SnowDeformationMath::PressesSnow(floating, noSnow && ground == 0, weightScale, kMinWeightScale))
				continue;
			Stamp stamp{};
			stamp.x = contact.centre.x;
			stamp.y = contact.centre.y;
			stamp.radius = contact.radius;
			stamp.depth = depth * weightScale * pressFactor;
			stamp.rim = rim * weightScale * pressFactor;
			TrackShapeMotion(contact.key, contact.centre, false, stamp.motionX, stamp.motionY);
			stamp.vanillaSnow = vanillaSnow;
			stamp.ground = ground;
			stamp.landZ = landZ;
			stamp.normalZ = normalZ;
			a_stamps.push_back(stamp);
		}
	}
}

uint8_t SnowDeformation::GroundKind(RE::TES* a_tes, const RE::NiPoint3& a_position) const
{
	if (!settings.SoftGround || !a_tes)
		return 0;
	const auto enabled = [this](uint32_t kind) -> uint8_t {
		return kind > 0 && kind < 7 && settings.SurfaceEnabled[kind] && settings.SurfaceDepth[kind] > 0.0f ? static_cast<uint8_t>(kind) : 0;
	};
	const auto fromMaterial = [](RE::MATERIAL_ID id) -> uint8_t {
		switch (id) {
		case RE::MATERIAL_ID::kMud: return 1;
		case RE::MATERIAL_ID::kSand: return 2;
		case RE::MATERIAL_ID::kAsh: return 3;
		case RE::MATERIAL_ID::kDirt: return 4;
		case RE::MATERIAL_ID::kGrass: return 5;
		case RE::MATERIAL_ID::kGravel:
		case RE::MATERIAL_ID::kStoneBroken: return 6;
		case RE::MATERIAL_ID::kStone:
		case RE::MATERIAL_ID::kStoneHeavy:
		case RE::MATERIAL_ID::kStoneStairs:
		case RE::MATERIAL_ID::kIce:
		case RE::MATERIAL_ID::kIceForm: return 7;
		default: return 0;
		}
	};
	std::string path;
	const auto normalizePath = [](const char* diffuse) {
		std::string value = diffuse ? diffuse : "";
		std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(c)); });
		return value;
	};
	const char* diffuse = nullptr;
	if (auto texture = a_tes->GetLandTexture(a_position)) {
		if (!settings.SurfaceFormOverrides.empty()) {
			if (const auto found = settings.SurfaceFormOverrides.find(std::format("{:08X}", texture->GetFormID())); found != settings.SurfaceFormOverrides.end())
				return enabled(found->second);
		}
		diffuse = texture->textureSet ? texture->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
		if (!settings.SurfaceTextureOverrides.empty() && diffuse) {
			path = normalizePath(diffuse);
			if (const auto found = settings.SurfaceTextureOverrides.find(path); found != settings.SurfaceTextureOverrides.end())
				return enabled(found->second);
		}
		if (auto material = texture->materialType) {
			if (IsVanillaSnow(material->materialID))
				return 0;
			if (const auto kind = fromMaterial(material->materialID); kind != 0)
				return enabled(kind);
		}
	}
	const auto material = a_tes->GetLandMaterialType(a_position);
	if (IsVanillaSnow(material))
		return 0;
	if (const auto kind = fromMaterial(material); kind != 0)
		return enabled(kind);
	if (path.empty())
		path = normalizePath(diffuse);
	if (const auto found = groundPathCache.find(path); found != groundPathCache.end())
		return enabled(found->second);
	if (groundPathCache.size() >= 512)
		groundPathCache.clear();
	const auto classify = [&path]() -> uint8_t {
		const auto leaf = path.substr(path.find_last_of("\\/") + 1);
		const auto has = [&leaf](std::string_view part) { return leaf.find(part) != std::string::npos; };
		if (has("snow") || has("ice")) return 0;
		if (leaf.starts_with("ash") || has("volcanicash") || has("ashland")) return 3;
		if (has("mud") || has("coastoceanfloor") || has("frozenmarshlichen")) return 1;
		if (has("sand") || has("coastbeach01") || has("coastbeach02")) return 2;
		if (has("gravel")) return 6;
		if (has("dirt") || has("forestfloor")) return 4;
		if (has("grass")) return 5;
		return 0;
	};
	const uint8_t kind = classify();
	groundPathCache.emplace(path, kind);
	return enabled(kind);
}

SnowDeformation::Stamp SnowDeformation::MakePressStamp(RE::TES* a_tes, const RE::NiPoint3& a_position, float a_radius, float a_landZ, float a_motionX, float a_motionY) const
{
	const float depth = std::clamp(settings.Depth, 1.0f, 20.0f);
	Stamp stamp{};
	stamp.x = a_position.x;
	stamp.y = a_position.y;
	stamp.radius = a_radius;
	stamp.depth = depth;
	stamp.rim = depth * kRimHeight;
	stamp.motionX = a_motionX;
	stamp.motionY = a_motionY;
	stamp.vanillaSnow = IsVanillaSnow(a_tes->GetLandMaterialType(a_position)) ? 1.0f : 0.0f;
	stamp.landZ = a_landZ;
	stamp.normalZ = LandNormalZ(a_tes, a_position, a_landZ);
	return stamp;
}

void SnowDeformation::HandBlob::Add(const Util::BodyCapsules::Capsule& a_capsule)
{
	const float3 centre = (a_capsule.pointA + a_capsule.pointB) * 0.5f;
	const float bottom = std::min(a_capsule.pointA.z, a_capsule.pointB.z) - a_capsule.radius;
	const float2 low(std::min(a_capsule.pointA.x, a_capsule.pointB.x) - a_capsule.radius, std::min(a_capsule.pointA.y, a_capsule.pointB.y) - a_capsule.radius);
	const float2 high(std::max(a_capsule.pointA.x, a_capsule.pointB.x) + a_capsule.radius, std::max(a_capsule.pointA.y, a_capsule.pointB.y) + a_capsule.radius);
	if (count == 0) {
		lowest = bottom;
		lowXY = low;
		highXY = high;
	} else {
		lowest = std::min(lowest, bottom);
		lowXY = float2(std::min(lowXY.x, low.x), std::min(lowXY.y, low.y));
		highXY = float2(std::max(highXY.x, high.x), std::max(highXY.y, high.y));
	}
	sum = sum + centre;
	move = move + a_capsule.move;
	++count;
}

void SnowDeformation::HandBlob::Resolve(float a_minRadius, float3& a_centre, float& a_radius) const
{
	const float3 mean = sum / static_cast<float>(count);
	a_radius = SnowDeformationMath::BlobRadius(highXY.x - lowXY.x, highXY.y - lowXY.y, a_minRadius);
	a_centre = float3(mean.x, mean.y, lowest + a_radius);
}

void SnowDeformation::AppendHandStamps(std::vector<Stamp>& a_stamps)
{
	handStamps.store(0, std::memory_order_relaxed);
	handProbeRadius.store(0.0f, std::memory_order_relaxed);
	auto tes = globals::game::tes;
	auto player = globals::game::player;
	if (!tes || !player || a_stamps.size() >= (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps))
		return;

	auto& tracker = Util::BodyCapsules::GetTracker();
	tracker.Update(kHandRange);

	const float reach = std::max(kGroundClearance, std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight));
	const RE::FormID playerID = player->GetFormID();
	size_t placed = 0;
	uint32_t seen = 0, noLand = 0, outOfReach = 0, resting = 0;
	const float wadeHeight = std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	auto place = [&](const RE::NiPoint3& a_position, float a_radius, float a_bottom, float a_landZ, float a_moveX, float a_moveY) {
		Stamp stamp = MakePressStamp(tes, a_position, a_radius, a_landZ, a_moveX, a_moveY);
		const float clearance = a_bottom - a_landZ;
		if (clearance <= kGroundClearance && stamp.vanillaSnow == 0.0f)
			stamp.ground = GroundKind(tes, a_position);
		if (clearance > kGroundClearance && wadeHeight > 0.0f) {
			if (!SnowDeformationMath::IsBrushing(a_moveX, a_moveY, kHandBrushMotion)) {
				++resting;
				return;
			}
			stamp.kind = kKindWade;
			stamp.depth = 0.0f;
			stamp.clearance = clearance;
			stamp.rim *= std::clamp(1.0f - clearance / wadeHeight, 0.0f, 1.0f);
		}
		a_stamps.push_back(stamp);
		++placed;
	};
	handNodes.store(static_cast<uint32_t>(tracker.GetHandNodeCount()), std::memory_order_relaxed);
	std::array<HandBlob, 2> blobs{};
	for (const auto& capsule : tracker.GetCapsules()) {
		if (!capsule.appendage || capsule.owner != playerID || capsule.remembered)
			continue;
		++seen;

		const float3 axis = capsule.pointB - capsule.pointA;
		if (!SnowDeformationMath::IsHeldItemCapsule(axis.Length(), kHandCapsuleLength)) {
			if (capsule.side == 0 || capsule.side == 1)
				blobs[capsule.side].Add(capsule);
			continue;
		}
		const float radius = std::max(capsule.radius, kHeldItemMinRadius);
		const size_t samples = SnowDeformationMath::CapsuleSampleCount(axis.Length(), radius, kMaxCapsuleSamples);
		for (size_t i = 0; i < samples; ++i) {
			if (placed >= kMaxHandStamps || a_stamps.size() >= (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps))
				break;
			const float3 point = capsule.pointA + axis * SnowDeformationMath::CapsuleSampleParameter(i, samples);
			const RE::NiPoint3 position(point.x, point.y, point.z);
			float landZ = 0.0f;
			const bool landed = tes->GetLandHeight(position, landZ);
			if (handProbeRadius.load(std::memory_order_relaxed) == 0.0f) {
				handProbeZ.store(position.z, std::memory_order_relaxed);
				handProbeLandZ.store(landed ? landZ : -99999.0f, std::memory_order_relaxed);
				handProbeRadius.store(radius, std::memory_order_relaxed);
			}
			if (!landed) {
				++noLand;
				continue;
			}
			if (!SnowDeformationMath::TouchesSnow(position.z, radius, landZ, reach, kBelowGroundLimit)) {
				++outOfReach;
				continue;
			}
			place(position, radius, point.z - radius, landZ, std::clamp(capsule.move.x, -kMaxContactMotion, kMaxContactMotion),
				std::clamp(capsule.move.y, -kMaxContactMotion, kMaxContactMotion));
		}
	}
	for (const auto& blob : blobs) {
		if (blob.count == 0 || placed >= kMaxHandStamps || a_stamps.size() >= (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps))
			continue;
		float3 centre;
		float radius = 0.0f;
		blob.Resolve(kHandMinRadius, centre, radius);
		const RE::NiPoint3 position(centre.x, centre.y, centre.z);
		float landZ = 0.0f;
		const bool landed = tes->GetLandHeight(position, landZ);
		if (seen > 0 && handProbeRadius.load(std::memory_order_relaxed) == 0.0f) {
			handProbeZ.store(position.z, std::memory_order_relaxed);
			handProbeLandZ.store(landed ? landZ : -99999.0f, std::memory_order_relaxed);
			handProbeRadius.store(radius, std::memory_order_relaxed);
		}
		if (!landed) {
			++noLand;
			continue;
		}
		if (!SnowDeformationMath::TouchesSnow(position.z, radius, landZ, reach, kBelowGroundLimit)) {
			++outOfReach;
			continue;
		}
		place(position, radius, centre.z - radius, landZ, std::clamp(blob.move.x / static_cast<float>(blob.count), -kMaxContactMotion, kMaxContactMotion),
			std::clamp(blob.move.y / static_cast<float>(blob.count), -kMaxContactMotion, kMaxContactMotion));
	}
	handStamps.store(static_cast<uint32_t>(placed), std::memory_order_relaxed);
	handCapsules.store(seen, std::memory_order_relaxed);
	handNoLand.store(noLand, std::memory_order_relaxed);
	handOutOfReach.store(outOfReach, std::memory_order_relaxed);
	handResting.store(resting, std::memory_order_relaxed);
}

void SnowDeformation::AppendHeatStamps(std::vector<Stamp>& a_stamps)
{
	const auto& snowCover = globals::features::snowCover;
	auto tes = globals::game::tes;
	if (!tes || !snowCover.loaded || !snowCover.fireMeltSettings.Enabled || a_stamps.size() >= (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps))
		return;

	const auto& fires = snowCover.perFrame.fireMelt;
	const float meltFloor = -std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight) * kHeatDepthScale;
	const uint32_t count = std::min<uint32_t>(fires.Count, static_cast<uint32_t>(std::size(fires.Spheres)));
	for (uint32_t i = 0; i < count && a_stamps.size() < (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps); ++i) {
		const auto& sphere = fires.Spheres[i];
		const RE::NiPoint3 position(sphere.x, sphere.y, sphere.z);
		float landZ = 0.0f;
		if (!tes->GetLandHeight(position, landZ) || std::abs(position.z - landZ) > 128.0f)
			continue;
		Stamp stamp{};
		stamp.x = position.x;
		stamp.y = position.y;
		stamp.radius = std::clamp(sphere.w * fires.RadiusScale * 0.5f, 8.0f, kExplosionMaxRadius);
		stamp.depth = kHeatMelt;
		stamp.rim = meltFloor;
		stamp.vanillaSnow = IsVanillaSnow(tes->GetLandMaterialType(position)) ? 1.0f : 0.0f;
		stamp.landZ = landZ;
		stamp.normalZ = LandNormalZ(tes, position, landZ);
		stamp.kind = kKindMelt;
		a_stamps.push_back(stamp);
	}
}

void SnowDeformation::QueueImpact(ImpactEvent a_event)
{
	if (!gatherEnabled.load(std::memory_order_relaxed) || !a_event.space || !IsFinite(a_event.position) || !IsFinite(a_event.direction))
		return;
	a_event.time = std::chrono::steady_clock::now();
	std::scoped_lock lock(impactLock);
	for (size_t i = 0; i < impactCount; ++i) {
		const auto& previous = impactQueue[(impactHead + i) % impactQueue.size()];
		if (previous.source == a_event.source && previous.kind == a_event.kind && a_event.time - previous.time < std::chrono::milliseconds(100) &&
			previous.position.GetSquaredDistance(a_event.position) < 256.0f)
			return;
	}
	if (impactCount == impactQueue.size())
		return;
	impactQueue[(impactHead + impactCount++) % impactQueue.size()] = a_event;
}

void SnowDeformation::AppendImpactStamps(std::vector<Stamp>& a_stamps)
{
	if (a_stamps.size() + 9 > (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps))
		return;
	ImpactEvent event{};
	bool found = false;
	{
		std::scoped_lock lock(impactLock);
		while (impactCount > 0) {
			event = impactQueue[impactHead];
			impactHead = (impactHead + 1) % impactQueue.size();
			--impactCount;
			if (std::chrono::steady_clock::now() - event.time < std::chrono::seconds(1)) {
				found = true;
				break;
			}
		}
	}
	if (found)
		BuildImpact(event, a_stamps);
}

void SnowDeformation::BuildImpact(const ImpactEvent& a_event, std::vector<Stamp>& a_stamps)
{
	auto tes = globals::game::tes;
	auto player = globals::game::player;
	if (!tes || !player || a_event.space != SpaceOf(player) || player->GetPosition().GetSquaredDistance(a_event.position) > kImpactReach * kImpactReach)
		return;
	float landZ = 0.0f;
	if (!tes->GetLandHeight(a_event.position, landZ))
		return;
	const float above = a_event.position.z - landZ;

	float reach = kImpactRadius;
	float depth = kImpactDepth;
	Pattern pattern{};
	if (a_event.kind == kImpactExplosion) {
		reach = std::clamp(a_event.radius * kExplosionRadiusScale, 0.0f, kExplosionMaxRadius);
		if (!(reach > 1.0f) || above < -16.0f || above >= reach)
			return;
		reach = std::sqrt(std::max(0.0f, reach * reach - above * above));
		depth = kExplosionDepth;
		pattern = ExplosionPattern(reach);
	} else if (a_event.kind == kImpactShout) {
		if (a_event.direction.z > 0.45f || above < 0.0f || above > 150.0f)
			return;
		reach = kShoutRange;
		depth = kShoutDepth;
		pattern = DirectionalPattern(reach, kShoutWidth, a_event.direction.x, a_event.direction.y, true);
	} else {
		if (above < -16.0f || above > 48.0f)
			return;
		const float planar = std::hypot(a_event.direction.x, a_event.direction.y);
		if (planar > std::abs(a_event.direction.z) * 0.35f && planar > 0.001f)
			pattern = DirectionalPattern(reach * 1.8f, reach, a_event.direction.x, a_event.direction.y, false);
		else
			pattern.strokes[pattern.count++] = { 0.0f, 0.0f, 0.0f, 0.0f, reach, 1.0f };
	}

	const float elementScale = a_event.element == kElementFrost ? 0.45f : (a_event.element == kElementFire ? 0.7f : 1.0f);
	const float blanket = std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	const float support = 1.0f + 2.0f * kRimWidth;
	for (size_t i = 0; i < pattern.count && a_stamps.size() < (staticGatherReady.load(std::memory_order_relaxed) ? kMaxCandidates : kMaxStamps); ++i) {
		const auto& stroke = pattern.strokes[i];
		RE::NiPoint3 point(a_event.position.x + stroke.x, a_event.position.y + stroke.y, landZ);
		float groundZ = 0.0f;
		if (!tes->GetLandHeight(point, groundZ))
			continue;
		point.z = groundZ + 3.0f;
		if (a_event.kind == kImpactShout) {
			const float distance = std::hypot(stroke.x, stroke.y);
			const float planar = std::max(std::hypot(a_event.direction.x, a_event.direction.y), 0.01f);
			const float beamZ = a_event.position.z + a_event.direction.z * distance / planar;
			if (beamZ - groundZ > 140.0f || beamZ - groundZ < -40.0f)
				continue;
		}
		RE::NiPoint3 origin = a_event.position;
		origin.z += 8.0f;
		if (!ClearPath(tes, origin, point))
			continue;

		Stamp stamp{};
		stamp.x = point.x;
		stamp.y = point.y;
		stamp.radius = stroke.radius / support;
		if (stamp.radius <= 0.5f)
			continue;
		stamp.motionX = stroke.motionX;
		stamp.motionY = stroke.motionY;
		stamp.depth = std::clamp(depth * elementScale * stroke.strength, 0.0f, kImpactMaxDepth);
		if (a_event.element == kElementFire)
			stamp.depth = std::clamp(std::max(stamp.depth, blanket * kImpactSnowMelt * stroke.strength), 0.0f, kImpactMaxDepth);
		stamp.rim = stamp.depth * kImpactRimScale;
		stamp.vanillaSnow = IsVanillaSnow(tes->GetLandMaterialType(point)) ? 1.0f : 0.0f;
		if (a_event.element != kElementFire && stamp.vanillaSnow == 0.0f)
			stamp.ground = GroundKind(tes, point);
		stamp.landZ = groundZ;
		stamp.normalZ = LandNormalZ(tes, point, groundZ);
		a_stamps.push_back(stamp);
	}
}

bool SnowDeformation::IsSinkBlocked(RE::Actor* a_actor) const
{
	if (!settings.SinkActors || settings.BlanketHeight > 0.0f || a_actor->IsDead() || a_actor->IsInRagdollState() || a_actor->IsOnMount())
		return true;
	if (auto state = a_actor->AsActorState(); state && state->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal)
		return true;
	auto controller = a_actor->GetCharController();
	if (!controller)
		return true;
	const auto support = controller->supportBody.get();
	if (!support)
		return false;
	const auto layer = support->collidable.GetCollisionLayer();
	return layer != RE::COL_LAYER::kTerrain && layer != RE::COL_LAYER::kGround;
}

void SnowDeformation::ApplySink(RE::TESObjectREFR* a_ref, ActorSink& a_state, float a_sink)
{
	auto root = a_ref ? a_ref->Get3D(false) : nullptr;
	auto node = FindSinkNode(root);
	if (!node) {
		a_state.applied = false;
		return;
	}

	const RE::NiPoint3 current = node->local.translate;
	const RE::NiPoint3 base = a_state.applied && current == a_state.written ? current - a_state.offset : current;
	RE::NiPoint3 offset;
	if (a_sink > 0.0f) {
		const auto& world = root->world;
		const float scale = world.scale > 1e-3f ? world.scale : 1.0f;
		offset = RE::NiPoint3(world.rotate.entry[2][0], world.rotate.entry[2][1], world.rotate.entry[2][2]) * (-a_sink / scale);
	}
	node->local.translate = base + offset;
	a_state.written = node->local.translate;
	a_state.offset = offset;
	a_state.applied = a_sink > 0.0f;
}

void SnowDeformation::RestoreActorSinks()
{
	for (auto& [id, state] : actorSinks) {
		if (state.applied) {
			if (auto ref = state.handle.get())
				ApplySink(ref.get(), state, 0.0f);
		}
	}
	actorSinks.clear();
	sunkActors = 0;
	deepestSink = 0.0f;
}

void SnowDeformation::UpdateActorSinks(const std::vector<RE::ActorPtr>& a_actors)
{
	gatherMeasured.clear();
	{
		std::scoped_lock lock(stampLock);
		gatherMeasured.swap(measuredSinks);
	}

	++sinkFrame;
	const bool paused = globals::game::ui && globals::game::ui->GameIsPaused();
	const float deltaTime = paused ? 0.0f : std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, kMaxDeltaTime);
	const float response = deltaTime > 0.0f ? 1.0f - std::exp(-deltaTime / kSinkResponse) : 0.0f;
	constexpr float amount = 1.0f;
	sunkActors = 0;
	deepestSink = 0.0f;

	for (const auto& actor : a_actors) {
		const RE::FormID id = actor->GetFormID();
		const auto measured = gatherMeasured.find(id);
		const bool blocked = IsSinkBlocked(actor.get());
		auto found = actorSinks.find(id);
		if (found == actorSinks.end()) {
			if (blocked || measured == gatherMeasured.end() || measured->second * amount < kMinSink)
				continue;
			found = actorSinks.emplace(id, ActorSink{ .handle = actor->GetHandle() }).first;
		}

		auto& state = found->second;
		state.frame = sinkFrame;
		if (blocked) {
			state.target = 0.0f;
		} else if (measured != gatherMeasured.end()) {
			state.target = measured->second * amount;
			state.sinceMeasure = 0.0f;
		} else if ((state.sinceMeasure += deltaTime) > kSinkHold) {
			state.target = 0.0f;
		}
		state.sink += (state.target - state.sink) * response;
		if (state.target <= 0.0f && state.sink < kMinSink)
			state.sink = 0.0f;

		ApplySink(actor.get(), state, state.sink);
		if (state.applied) {
			++sunkActors;
			deepestSink = std::max(deepestSink, state.sink);
		}
	}

	for (auto it = actorSinks.begin(); it != actorSinks.end();) {
		auto& state = it->second;
		if (state.frame == sinkFrame && (state.applied || state.target > 0.0f)) {
			++it;
			continue;
		}
		if (state.frame != sinkFrame && state.applied) {
			if (auto ref = state.handle.get())
				ApplySink(ref.get(), state, 0.0f);
		}
		it = actorSinks.erase(it);
	}
}

const SnowDeformation::RaceTraits& SnowDeformation::TraitsOf(const RE::TESRace* a_race)
{
	auto found = raceTraits.find(a_race->GetFormID());
	if (found == raceTraits.end()) {
		RaceTraits traits;
		traits.ghost = a_race->HasKeywordString("ActorTypeGhost");
		const char* name = a_race->GetName();
		traits.coldAdapted = traits.ghost || (name && SnowDeformationMath::IsColdAdaptedName(name));
		found = raceTraits.emplace(a_race->GetFormID(), traits).first;
	}
	return found->second;
}

bool SnowDeformation::IsGhost(RE::Actor* a_actor)
{
	auto race = a_actor->GetRace();
	return race && TraitsOf(race).ghost;
}

bool SnowDeformation::IsColdAdapted(RE::Actor* a_actor)
{
	auto base = a_actor->GetActorBase();
	if (!base)
		return false;
	auto found = coldBases.find(base->GetFormID());
	if (found == coldBases.end()) {
		auto race = a_actor->GetRace();
		const char* name = base->GetName();
		const bool cold = (race && TraitsOf(race).coldAdapted) || (name && SnowDeformationMath::IsColdAdaptedName(name));
		found = coldBases.emplace(base->GetFormID(), cold).first;
	}
	return found->second;
}

void SnowDeformation::ClearMoverSlow()
{
	std::scoped_lock lock(slowMutex);
	actorSlows.clear();
	slowedMovers.store(0, std::memory_order_relaxed);
}

void SnowDeformation::UpdateMoverSlow(const std::vector<RE::ActorPtr>& a_actors)
{
	auto tes = globals::game::tes;
	++slowFrame;
	const float blanket = std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	const bool active = gatherOnUpdate && tes && settings.SnowSlowsMovers && blanket > 0.0f && !Util::IsInterior();
	const bool coverActive = IsSnowCoverActive();
	const float deltaTime = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, kMaxDeltaTime);
	const float response = 1.0f - std::exp(-deltaTime / kSlowResponse);

	for (const auto& actor : a_actors) {
		const RE::FormID id = actor->GetFormID();
		float cut = 0.0f;
		auto controller = active ? actor->GetCharController() : nullptr;
		if (controller && !IsColdAdapted(actor.get()) && controller->context.currentState == RE::hkpCharacterStateType::kOnGround && !actor->IsDead() && !actor->IsInRagdollState() && !actor->IsOnMount()) {
			const RE::NiPoint3 position = actor->GetPosition();
			float landZ = 0.0f;
			if (tes->GetLandHeight(position, landZ) && ((coverActive && globals::features::snowCover.SnowAmountAt(position) >= kSlowMinCoverage) || IsVanillaSnow(tes->GetLandMaterialType(position)))) {
				const float legHeight = std::max(kSlowLegFraction * (actor->GetBoundMax().z - actor->GetBoundMin().z), kSlowMinLeg);
				cut = SnowDeformationMath::WadeSlowdown(blanket - (position.z - landZ), legHeight, settings.SnowSlowStrength);
				if (actor.get() == globals::game::player)
					playerBuried.store(blanket - (position.z - landZ), std::memory_order_relaxed);
			}
		}

		std::scoped_lock lock(slowMutex);
		auto found = actorSlows.find(id);
		if (found == actorSlows.end()) {
			if (cut <= kSlowMinCut)
				continue;
			found = actorSlows.emplace(id, ActorSlow{}).first;
		}
		auto& state = found->second;
		state.frame = slowFrame;
		state.target = cut;
		state.cut += (cut - state.cut) * response;
		if (actor.get() == globals::game::player)
			playerSlowCut.store(state.cut, std::memory_order_relaxed);
	}

	std::scoped_lock lock(slowMutex);
	for (auto it = actorSlows.begin(); it != actorSlows.end();)
		it = (it->second.frame != slowFrame || (it->second.cut <= kSlowMinCut && it->second.target <= kSlowMinCut)) ? actorSlows.erase(it) : std::next(it);
	slowedMovers.store(static_cast<uint32_t>(actorSlows.size()), std::memory_order_relaxed);
}

void SnowDeformation::RebuildActivity(Level& a_level)
{
	std::array<float, kWindowSpan * kWindowSpan> bounds{};
	for (const auto& slot : a_level.slots) {
		if (!slot.active)
			continue;
		const int32_t x = slot.tileX - a_level.windowTileX + kWindowTiles;
		const int32_t y = slot.tileY - a_level.windowTileY + kWindowTiles;
		if (x >= 0 && x < kWindowSpan && y >= 0 && y < kWindowSpan)
			bounds[y * kWindowSpan + x] = slot.bound;
	}

	a_level.activity.fill(0.0f);
	a_level.activitySum.fill(0);
	for (int32_t y = 0; y < kWindowSpan; ++y) {
		for (int32_t x = 0; x < kWindowSpan; ++x) {
			float dilated = 0.0f;
			for (int32_t dy = -1; dy <= 1; ++dy) {
				for (int32_t dx = -1; dx <= 1; ++dx) {
					const int32_t nx = x + dx;
					const int32_t ny = y + dy;
					if (nx >= 0 && nx < kWindowSpan && ny >= 0 && ny < kWindowSpan)
						dilated = std::max(dilated, bounds[ny * kWindowSpan + nx]);
				}
			}
			const uint32_t slotX = static_cast<uint32_t>(a_level.windowTileX + x - kWindowTiles) & (kSlots - 1);
			const uint32_t slotY = static_cast<uint32_t>(a_level.windowTileY + y - kWindowTiles) & (kSlots - 1);
			a_level.activity[slotY * kSlots + slotX] = dilated;
			a_level.activitySum[(y + 1) * (kWindowSpan + 1) + (x + 1)] = static_cast<uint16_t>(
				(dilated > 0.0f ? 1 : 0) + a_level.activitySum[y * (kWindowSpan + 1) + (x + 1)] + a_level.activitySum[(y + 1) * (kWindowSpan + 1) + x] - a_level.activitySum[y * (kWindowSpan + 1) + x]);
		}
	}

	globals::d3d::context->UpdateSubresource(a_level.activityTexture->resource.get(), 0, nullptr, a_level.activity.data(), kSlots * sizeof(float), 0);
	a_level.activityDirty = false;
}

bool SnowDeformation::OverlapsLevel(const Level& a_level, const RE::NiBound& a_bound) const
{
	if (!a_level.windowValid || !a_level.anyActive)
		return false;
	const double originX = static_cast<double>(a_level.windowTileX) * a_level.tileSize;
	const double originY = static_cast<double>(a_level.windowTileY) * a_level.tileSize;
	const double radius = (a_bound.radius > 0.0f ? a_bound.radius : 1.0e6f) + 2.0 * a_level.tileSize + 64.0;
	const int32_t x0 = std::max(FloorDiv(a_bound.center.x - originX - radius, a_level.tileSize) + kWindowTiles, 0);
	const int32_t x1 = std::min(FloorDiv(a_bound.center.x - originX + radius, a_level.tileSize) + kWindowTiles, kWindowSpan - 1);
	const int32_t y0 = std::max(FloorDiv(a_bound.center.y - originY - radius, a_level.tileSize) + kWindowTiles, 0);
	const int32_t y1 = std::min(FloorDiv(a_bound.center.y - originY + radius, a_level.tileSize) + kWindowTiles, kWindowSpan - 1);
	if (x0 > x1 || y0 > y1)
		return false;
	constexpr int32_t stride = kWindowSpan + 1;
	const int32_t sum = a_level.activitySum[(y1 + 1) * stride + (x1 + 1)] - a_level.activitySum[y0 * stride + (x1 + 1)] - a_level.activitySum[(y1 + 1) * stride + x0] + a_level.activitySum[y0 * stride + x0];
	return sum > 0;
}

bool SnowDeformation::OverlapsActivity(const RE::NiBound& a_bound) const
{
	for (const auto& level : levels) {
		if (OverlapsLevel(level, a_bound))
			return true;
	}
	return false;
}

void SnowDeformation::UpdateLevel(uint32_t a_index, const RE::NiPoint3& a_position, float a_decay, float a_deltaTime, float a_snowfall, bool a_sinking, bool a_gateSnowCover, bool a_skylightingReady)
{
	auto& level = levels[a_index];
	const bool fine = a_index == 0;
	const Level* coarse = fine ? &levels[1] : nullptr;

	const int32_t tileX = FloorDiv(a_position.x, level.tileSize);
	const int32_t tileY = FloorDiv(a_position.y, level.tileSize);
	if (!level.windowValid || std::abs(tileX - level.windowTileX) > kWindowTiles || std::abs(tileY - level.windowTileY) > kWindowTiles)
		ClearLevel(level);
	if (!level.windowValid || tileX != level.windowTileX || tileY != level.windowTileY) {
		++fieldSerial;
		level.activityDirty = true;
	}
	level.prevValid = level.windowValid;
	level.prevTileX = level.windowTileX;
	level.prevTileY = level.windowTileY;
	level.windowValid = true;
	level.windowTileX = tileX;
	level.windowTileY = tileY;

	std::array<TileEntry, kMaxTileEntries> entries{};
	std::array<int16_t, kSlots * kSlots> entryOfSlot;
	entryOfSlot.fill(-1);
	uint32_t entryCount = 0;
	auto setEntry = [&](uint32_t a_slot, int32_t a_flags) {
		const auto& slot = level.slots[a_slot];
		int16_t index = entryOfSlot[a_slot];
		if (index < 0) {
			index = static_cast<int16_t>(entryCount++);
			entryOfSlot[a_slot] = index;
		}
		auto& entry = entries[index];
		entry.packed = static_cast<int32_t>(a_slot & (kSlots - 1)) | static_cast<int32_t>((a_slot / kSlots) << 8) | (a_flags << 16);
		entry.tileX = slot.tileX;
		entry.tileY = slot.tileY;
	};
	auto slotIndex = [](int32_t a_tileX, int32_t a_tileY) {
		return (static_cast<uint32_t>(a_tileY) & (kSlots - 1)) * kSlots + (static_cast<uint32_t>(a_tileX) & (kSlots - 1));
	};
	auto inWindow = [](int32_t a_tileX, int32_t a_tileY, int32_t a_centreX, int32_t a_centreY) {
		return std::abs(a_tileX - a_centreX) <= kWindowTiles && std::abs(a_tileY - a_centreY) <= kWindowTiles;
	};

	for (uint32_t i = 0; i < level.slots.size(); ++i) {
		auto& slot = level.slots[i];
		if (!slot.active)
			continue;
		float slotDecay = surfaceResponse[0].w;
		for (size_t kind = 1; kind < surfaceResponse.size(); ++kind)
			if ((slot.surfaceMask & (1u << kind)) != 0)
				slotDecay = std::max(slotDecay, surfaceResponse[kind].w);
		slot.bound *= slotDecay;
		if (!inWindow(slot.tileX, slot.tileY, tileX, tileY) || slot.bound < kActiveEpsilon) {
			setEntry(i, kFlagClear);
			slot.active = false;
			slot.bound = 0.0f;
			level.activityDirty = true;
		} else if (slotDecay < 1.0f) {
			setEntry(i, 0);
			level.activityDirty = true;
		}
	}

	const bool seeding = coarse && coarse->windowValid && coarse->anyActive;
	if (seeding) {
		constexpr int32_t ratio = static_cast<int32_t>(kCoarseScale);
		for (const auto& coarseSlot : coarse->slots) {
			if (!coarseSlot.active)
				continue;
			for (int32_t fy = coarseSlot.tileY * ratio; fy < (coarseSlot.tileY + 1) * ratio; ++fy) {
				for (int32_t fx = coarseSlot.tileX * ratio; fx < (coarseSlot.tileX + 1) * ratio; ++fx) {
					if (!inWindow(fx, fy, tileX, tileY) || (level.prevValid && inWindow(fx, fy, level.prevTileX, level.prevTileY)))
						continue;
					const uint32_t index = slotIndex(fx, fy);
					auto& slot = level.slots[index];
					if (slot.active)
						continue;
					slot = { fx, fy, coarseSlot.bound, true, coarseSlot.surfaceMask };
					setEntry(index, kFlagFresh | kFlagSeed);
					level.activityDirty = true;
				}
			}
		}
	}

	UpdateParams updateParams{};
	updateParams.Selection.x = staticSelectionValid ? 1.0f : 0.0f;
	const double originX = static_cast<double>(tileX) * level.tileSize;
	const double originY = static_cast<double>(tileY) * level.tileSize;
	const float carve = blanketActive ? blanketHeight : 0.0f;

	for (uint32_t i = 0; i < frameStampCount; ++i) {
		const auto& stamp = frameStamps[i];
		const float snow = stampSnow[i];
		const float reach = stampReach[i];
		const float localX = static_cast<float>(stamp.x - originX);
		const float localY = static_cast<float>(stamp.y - originY);
		const float lowX = localX + std::min(0.0f, -stamp.motionX) - reach;
		const float lowY = localY + std::min(0.0f, -stamp.motionY) - reach;
		const float highX = localX + std::max(0.0f, -stamp.motionX) + reach;
		const float highY = localY + std::max(0.0f, -stamp.motionY) + reach;
		const bool wade = stamp.kind == kKindWade;
		const float stampCarve = wade ? std::max(carve - stamp.clearance, 0.0f) : carve;
		const float stampBound = stamp.kind == kKindMelt  ? std::max(-stamp.rim, 2.0f * kActiveEpsilon) :
		                         stamp.kind == kKindProbe ? 2.0f * kActiveEpsilon :
		                                                    std::max(stamp.depth * std::max(1.0f, surfaceResponse[stamp.ground].x) * (1.0f + kChurn) * snow + stampCarve, stamp.rim * std::max(1.0f, surfaceResponse[stamp.ground].z) * (1.0f + kRimNoise) * snow);

		updateParams.Stamps[i] = { localX, localY, stamp.radius, stamp.depth };
		updateParams.StampShape[i] = { stamp.forwardX, stamp.forwardY, stamp.halfWidth, stamp.rim };
		updateParams.StampMotion[i] = { stamp.motionX, stamp.motionY, stamp.vanillaSnow, stamp.kind == kKindProbe ? 0.0f : carve };
		updateParams.StampSurface[i] = { stamp.landZ, stamp.normalZ, stamp.kind == kKindMelt ? 1.0f : (stamp.ground ? 1.0f + static_cast<float>(stamp.ground) : 0.0f), wade ? 1.0f + stamp.clearance : 0.0f };
		updateParams.StampBounds[i] = { lowX, lowY, highX, highY };
		updateParams.StampCandidate[i].x = static_cast<float>(stamp.candidateIndex);

		const int32_t tx0 = std::max(FloorDiv(lowX, level.tileSize), -kWindowTiles);
		const int32_t tx1 = std::min(FloorDiv(highX, level.tileSize), kWindowTiles);
		const int32_t ty0 = std::max(FloorDiv(lowY, level.tileSize), -kWindowTiles);
		const int32_t ty1 = std::min(FloorDiv(highY, level.tileSize), kWindowTiles);
		for (int32_t ty = ty0; ty <= ty1; ++ty) {
			for (int32_t tx = tx0; tx <= tx1; ++tx) {
				const int32_t absoluteX = tileX + tx;
				const int32_t absoluteY = tileY + ty;
				const uint32_t index = slotIndex(absoluteX, absoluteY);
				auto& slot = level.slots[index];
				if (slot.active && slot.tileX == absoluteX && slot.tileY == absoluteY) {
					slot.bound = std::max(slot.bound, stampBound);
					slot.surfaceMask |= static_cast<uint8_t>(1u << stamp.ground);
					const int16_t existing = entryOfSlot[index];
					setEntry(index, existing >= 0 ? (entries[existing].packed >> 16) & (kFlagFresh | kFlagSeed) : 0);
				} else {
					slot = { absoluteX, absoluteY, stampBound, true, static_cast<uint8_t>(1u | (1u << stamp.ground)) };
					setEntry(index, seeding ? (kFlagFresh | kFlagSeed) : kFlagFresh);
				}
				level.activityDirty = true;
			}
		}
	}

	auto context = globals::d3d::context;
	const bool runBlanket = fine && blanketActive && blanketCS;
	if (entryCount > 0 || runBlanket || (fine && probeStampsPresent)) {
		auto& skylighting = globals::features::skylighting;
		const double coarseOriginX = coarse ? static_cast<double>(coarse->windowTileX) * coarse->tileSize : 0.0;
		const double coarseOriginY = coarse ? static_cast<double>(coarse->windowTileY) * coarse->tileSize : 0.0;

		updateParams.Control = { a_decay, static_cast<float>(frameStampCount), level.cellSize, kShoulder };
		updateParams.Shape = { kRimWidth, kRimNoise, kChurn, std::lerp(kReposeSlope, kSnowfallReposeSlope, a_snowfall) };
		const float reposeStep = SnowDeformationMath::ReposeStep(std::lerp(kReposeRate, kSnowfallReposeRate, a_snowfall), a_deltaTime);
		updateParams.Options = { a_gateSnowCover ? 1.0f : 0.0f, a_skylightingReady ? 1.0f : 0.0f, seeding ? 1.0f : 0.0f, reposeStep };
		updateParams.EyeOffset = { static_cast<float>(originX - snapshotEye.x), static_cast<float>(originY - snapshotEye.y), -snapshotEye.z, 0.0f };
		updateParams.Probe = { level.tileSize * 0.5f, level.fadeStart, 1.0f / (level.fadeEnd - level.fadeStart), kProbeSpan };
		updateParams.OriginCell[0] = tileX * static_cast<int32_t>(kTileTexels);
		updateParams.OriginCell[1] = tileY * static_cast<int32_t>(kTileTexels);
		updateParams.OriginCell[2] = coarse ? static_cast<int32_t>((static_cast<uint32_t>(coarse->windowTileX) & (kSlots - 1)) * kTileTexels) : 0;
		updateParams.OriginCell[3] = coarse ? static_cast<int32_t>((static_cast<uint32_t>(coarse->windowTileY) & (kSlots - 1)) * kTileTexels) : 0;
		updateParams.BlanketCell[0] = blanketMinX;
		updateParams.BlanketCell[1] = blanketMinY;
		updateParams.BlanketShape = { blanketHeight, 0.0f, 0.0f, 0.0f };
		updateParams.BlanketFade = { static_cast<float>(static_cast<double>(blanketCentre.x) - originX), static_cast<float>(static_cast<double>(blanketCentre.y) - originY),
			kBlanketFadeStart, 1.0f / (kBlanketFadeEnd - kBlanketFadeStart) };
		updateParams.Coarse = { static_cast<float>(originX - coarseOriginX), static_cast<float>(originY - coarseOriginY), coarse ? 1.0f / coarse->cellSize : 0.0f, a_deltaTime };
		std::copy(surfaceResponse.begin(), surfaceResponse.end(), updateParams.SurfaceResponse);
		updateConstants->Update(updateParams);

		ID3D11Buffer* constants[1] = { updateConstants->CB() };
		ID3D11Buffer* liveBuffers[2] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
		ID3D11Buffer* sharedBuffers[2] = { snapshotValid ? sharedSnapshot.get() : liveBuffers[0], snapshotValid ? featureSnapshot.get() : liveBuffers[1] };
		ID3D11SamplerState* samplers[2] = { linearSampler.get(), fieldSampler.get() };
		ID3D11ShaderResourceView* snowMap = a_gateSnowCover ? globals::features::snowCover.views[6].get() : nullptr;
		ID3D11ShaderResourceView* probes = a_skylightingReady ? skylighting.texProbeArray->srv.get() : nullptr;

		CS_GPU_PASS_SELECT(fine, "SnowDeformation::Update", "SnowDeformation::UpdateCoarse");
		context->CSSetConstantBuffers(0, 1, constants);
		context->CSSetConstantBuffers(5, 2, sharedBuffers);
		context->CSSetSamplers(0, 2, samplers);

		if (entryCount > 0) {
			tileList->Update(entries.data(), sizeof(TileEntry) * entries.size());
			{
				constexpr uint32_t copyBlocks = (kTileTexels + 2 + 7) / 8;
				ID3D11ShaderResourceView* copyResources[4] = { level.texture->srv.get(), nullptr, nullptr, tileList->SRV() };
				ID3D11UnorderedAccessView* copyUAV = beforeTexture->uav.get();
				context->CSSetShaderResources(0, 4, copyResources);
				context->CSSetUnorderedAccessViews(0, 1, &copyUAV, nullptr);
				context->CSSetShader(copyCS.get(), nullptr, 0);
				context->Dispatch(copyBlocks * copyBlocks, entryCount, 1);
				ID3D11ShaderResourceView* nullSource = nullptr;
				ID3D11UnorderedAccessView* nullCopyUAV = nullptr;
				context->CSSetShaderResources(0, 1, &nullSource);
				context->CSSetUnorderedAccessViews(0, 1, &nullCopyUAV, nullptr);
			}
			ID3D11ShaderResourceView* raise = blanketActive && blanketTexture ? blanketTexture->srv.get() : nullptr;
			ID3D11ShaderResourceView* resources[8] = { nullptr, snowMap, probes, tileList->SRV(), raise, beforeTexture->srv.get(), seeding ? coarse->texture->srv.get() : nullptr, staticSelectionValid ? staticSelection->srv.get() : nullptr };
			ID3D11UnorderedAccessView* uav = level.texture->uav.get();
			context->CSSetShaderResources(0, 8, resources);
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->CSSetShader(updateCS.get(), nullptr, 0);
			context->Dispatch((kTileTexels / 8) * (kTileTexels / 8), entryCount, 1);
			if (fine && (a_sinking || probeStampsPresent))
				DispatchProbes(frameStampCount);
		}

		if (entryCount == 0 && fine && probeStampsPresent)
			DispatchProbes(frameStampCount);

		if (runBlanket) {
			ID3D11ShaderResourceView* resources[5] = { nullptr, snowMap, probes, nullptr, blanketLandTexture->srv.get() };
			ID3D11UnorderedAccessView* uav = blanketTexture->uav.get();
			context->CSSetSamplers(0, 2, samplers);
			context->CSSetShaderResources(0, 5, resources);
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->CSSetShader(blanketCS.get(), nullptr, 0);
			context->Dispatch(kBlanketTexels / 8, kBlanketTexels / 8, 1);
		}

		ID3D11ShaderResourceView* nullResources[8] = {};
		ID3D11UnorderedAccessView* nullUAV = nullptr;
		ID3D11Buffer* nullBuffer = nullptr;
		context->CSSetShaderResources(0, 8, nullResources);
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		context->CSSetConstantBuffers(0, 1, &nullBuffer);
		context->CSSetConstantBuffers(5, 2, liveBuffers);
		context->CSSetShader(nullptr, nullptr, 0);
		if (entryCount > 0)
			++fieldSerial;
	}
	debug.dispatchedTiles += entryCount;

	level.anyActive = false;
	level.maxBound = 0.0f;
	for (const auto& slot : level.slots) {
		if (slot.active) {
			level.anyActive = true;
			level.maxBound = std::max(level.maxBound, slot.bound);
			++debug.activeTiles;
		}
	}

	if (level.activityDirty)
		RebuildActivity(level);
}

void SnowDeformation::UpdateField()
{
	EndLandscapeDraw();
	prepassRouted.clear();
	prepassRejected.clear();
	mainCamera.valid = false;
	boundCamera.valid = false;
	debugShown = debug;
	debug = {};
	wadeEmitters.clear();
	wadeFrame = globals::state->frameCount;

	const bool active = IsActiveContext();
	gatherEnabled.store(active, std::memory_order_relaxed);
	const auto& coverFeature = globals::features::snowCover;
	const uint8_t coverState = static_cast<uint8_t>((coverFeature.loaded && coverFeature.wsettings.EnableSnowCover ? 1u : 0u) |
		(IsSnowCoverActive() ? 2u : 0u));
	const bool coverChanged = active && lastSnowCoverState != 0xFF && lastSnowCoverState != coverState;
	lastSnowCoverState = active ? coverState : static_cast<uint8_t>(0xFF);
	if (coverChanged) {
		// The single-layer field cannot preserve independent buried ground and snow prints.
		ClearField();
		if (blanketTexture) {
			const float zeros[4] = {};
			globals::d3d::context->ClearUnorderedAccessViewFloat(blanketTexture->uav.get(), zeros);
		}
		// Use the existing gather-thread reset for actor sinks, mover slow and motion history.
		loadClearMotion.store(true, std::memory_order_relaxed);
		std::scoped_lock lock(stampLock);
		pendingStamps.clear();
		measuredSinks.clear();
		measuredDepth.clear();
		measuredBlanket.clear();
	}
	if (commandClearField.exchange(false, std::memory_order_relaxed))
		ClearField();
	if (loadClearField.exchange(false, std::memory_order_relaxed)) {
		ClearField();
		lightingRejected.clear();
		std::scoped_lock lock(stampLock);
		pendingStamps.clear();
		measuredSinks.clear();
		measuredDepth.clear();
		measuredBlanket.clear();
	}
	if (!gatherOnUpdate)
		GatherStamps();
	{
		std::scoped_lock lock(decalLock);
		for (auto it = decalGeometries.begin(); it != decalGeometries.end();)
			it = (!active || it->second->GetRefCount() <= 1) ? decalGeometries.erase(it) : std::next(it);
	}
	if (!active) {
		if (windowValid)
			ClearField();
		std::scoped_lock lock(stampLock);
		pendingStamps.clear();
		return;
	}
	if (globals::state->isMapMenuOpen || !EnsureShaders() || !beforeTexture || !globals::state->sharedDataCB || !globals::state->featureDataCB)
		return;

	auto player = globals::game::player;
	auto worldspaceForm = player->GetWorldspace();
	if (!worldspaceForm)
		return;
	const RE::NiPoint3 position = player->GetPosition();
	const RE::FormID worldspace = worldspaceForm->GetFormID();
	if (!windowValid || worldspace != windowWorldspace)
		ClearField();
	windowValid = true;
	windowWorldspace = worldspace;

	ReadProbes();
	UpdateBlanket(position, worldspace);
	{
		std::scoped_lock lock(stampLock);
		frameStamps.swap(pendingStamps);
		pendingStamps.clear();
	}
	// Do not apply stamps gathered against the old cover state or its invalidated snapshot.
	if (coverChanged)
		frameStamps.clear();

	const bool paused = globals::game::ui && globals::game::ui->GameIsPaused();
	const float deltaTime = paused ? 0.0f : std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, kMaxDeltaTime);
	float snowfall = 0.0f;
	if (auto sky = globals::game::sky; sky && sky->currentWeather) {
		const auto snows = [](const RE::TESWeather* a_weather) { return a_weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow); };
		const bool currentSnows = snows(sky->currentWeather);
		snowfall = SnowDeformationMath::BlendSnowfall(sky->lastWeather ? snows(sky->lastWeather) : currentSnows, currentSnows, sky->currentWeatherPct);
	}
	const float keepPerSecond = SnowDeformationMath::KeepPerSecond(std::clamp(settings.Lifetime, 10.0f, 1800.0f), kSnowfallRefill, snowfall);
	const float snowDecay = deltaTime > 0.0f ? std::pow(keepPerSecond, deltaTime) : 1.0f;
	float rainfall = 0.0f;
	if (auto sky = globals::game::sky; sky && sky->currentWeather) {
		const auto rains = [](const RE::TESWeather* weather) { return weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy) ? 1.0f : 0.0f; };
		const float current = rains(sky->currentWeather);
		rainfall = sky->lastWeather ? std::lerp(rains(sky->lastWeather), current, std::clamp(sky->currentWeatherPct, 0.0f, 1.0f)) : current;
	}
	surfaceResponse[0] = { 1.0f, 1.0f, 1.0f, snowDecay };
	float decay = snowDecay; // Conservative upper bound for tile retirement.
	for (size_t i = 1; i < surfaceResponse.size(); ++i) {
		const bool enabled = settings.SoftGround && i < 7 && settings.SurfaceEnabled[i] && settings.SurfaceDepth[i] > 0.0f;
		const float keep = SnowDeformationMath::GroundKeep(settings.Lifetime, settings.SurfaceLifetime[i], rainfall, i == 2, enabled, deltaTime);
		surfaceResponse[i] = { enabled ? settings.SurfaceDepth[i] * (i == 1 ? 1.0f + 0.5f * rainfall : 1.0f) : 0.0f, settings.SurfaceRadius[i], settings.SurfaceRim[i], keep };
		decay = std::max(decay, keep);
	}

	const bool snowCover = IsSnowCoverActive();
	const auto& staticSky = globals::features::skylighting;
	for (uint32_t i = 0; i < frameStamps.size(); ++i) {
		auto& stamp = frameStamps[i];
		stamp.candidateIndex = i;
		if (stamp.kind != kKindPress || !settings.SoftGround || surfaceResponse[stamp.ground].x <= 0.0f)
			stamp.ground = 0;
		const float reach = std::max(stamp.radius, stamp.halfWidth) * std::max(1.0f, surfaceResponse[stamp.ground].y) * (1.0f + 2.0f * kRimWidth) + 2.0f * kCellSize * kCoarseScale;
		const float snow = stamp.ground != 0 ? 1.0f : std::max(stamp.vanillaSnow, snowCover ? SnowCoverUpperBound(stamp, reach) : 0.0f);
		const float wade = stamp.kind == kKindWade ? blanketHeight - stamp.clearance : 0.0f;
		stamp.landscapeCandidate = !stamp.staticOnly && !((stamp.kind == kKindWade || stamp.kind == kKindProbe) && !blanketActive) &&
			(stamp.kind == kKindProbe || snow * std::max({ stamp.depth * std::max(1.0f, surfaceResponse[stamp.ground].x), stamp.rim * std::max(1.0f, surfaceResponse[stamp.ground].z), wade }) >= kActiveEpsilon);
	}
	UpdateStaticField(position, snowDecay, snowCover && snapshotValid, updateSkylighting && staticSky.loaded && staticSky.texProbeArray && staticSky.texProbeArray->srv);
	probeOwners.clear();
	probeStampsPresent = false;
	stampSnow.clear();
	stampReach.clear();
	std::vector<std::pair<RE::FormID, float>> offSnow;
	uint32_t kept = 0;
	std::unordered_map<RE::FormID, uint32_t> fallbackOwnerCounts;
	for (size_t s = 0; s < frameStamps.size() && kept < (staticSelectionValid ? kMaxCandidates : kMaxStamps); ++s) {
		auto stamp = frameStamps[s];
		if (stamp.staticOnly)
			continue;
		if (stamp.kind != kKindPress || !settings.SoftGround || surfaceResponse[stamp.ground].x <= 0.0f)
			stamp.ground = 0;
		if ((stamp.kind == kKindWade || stamp.kind == kKindProbe) && !blanketActive)
			continue;
		const float reach = std::max(stamp.radius, stamp.halfWidth) * std::max(1.0f, surfaceResponse[stamp.ground].y) * (1.0f + 2.0f * kRimWidth) + 2.0f * kCellSize * kCoarseScale;
		const float snow = stamp.ground != 0 ? 1.0f : std::max(stamp.vanillaSnow, snowCover ? SnowCoverUpperBound(stamp, reach) : 0.0f);
		const float wade = stamp.kind == kKindWade ? blanketHeight - stamp.clearance : 0.0f;
		if (stamp.kind != kKindProbe && snow * std::max({ stamp.depth * std::max(1.0f, surfaceResponse[stamp.ground].x), stamp.rim * std::max(1.0f, surfaceResponse[stamp.ground].z), wade }) < kActiveEpsilon) {
			offSnow.emplace_back(stamp.owner, 0.0f);
			continue;
		}
		if (!staticSelectionValid && stamp.owner && fallbackOwnerCounts[stamp.owner]++ >= kMaxStampsPerActor)
			continue;
		frameStamps[kept++] = stamp;
		probeStampsPresent = probeStampsPresent || stamp.kind == kKindProbe || (staticSelectionValid && stamp.kind == kKindWade);
		stampSnow.push_back(snow);
		stampReach.push_back(reach);
		probeOwners.push_back(stamp.owner);
		if (stamp.kind == kKindWade && !staticSelectionValid)
			wadeEmitters.push_back({ static_cast<float>(stamp.x), static_cast<float>(stamp.y), stamp.landZ, stamp.clearance, stamp.radius, stamp.halfWidth,
				stamp.forwardX, stamp.forwardY, stamp.motionX, stamp.motionY, stamp.owner, stamp.trail });
	}
	frameStampCount = kept;
	debug.stamps = kept;

	const bool sinking = settings.SinkActors && settings.BlanketHeight <= 0.0f;
	if (sinking) {
		std::erase_if(offSnow, [this](const auto& a_entry) { return std::find(probeOwners.begin(), probeOwners.end(), a_entry.first) != probeOwners.end(); });
		PublishMeasurements(offSnow);
	}

	auto& skylighting = globals::features::skylighting;
	const bool gateSnowCover = snowCover && snapshotValid;
	const bool skylightingReady = gateSnowCover && updateSkylighting && skylighting.loaded && skylighting.texProbeArray && skylighting.texProbeArray->srv;
	debug.snowCover = gateSnowCover;
	debug.snowfall = snowfall;

	for (uint32_t i = kLevels; i-- > 0;)
		UpdateLevel(i, position, decay, deltaTime, snowfall, sinking, gateSnowCover, skylightingReady);
}

void SnowDeformation::UpdateBlanket(const RE::NiPoint3& a_position, RE::FormID a_worldspace)
{
	const float height = std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	const bool wasActive = blanketActive;
	const float lastHeight = blanketHeight;
	blanketActive = false;
	blanketHeight = height;

	auto tes = globals::game::tes;
	if (height > 0.0f && tes && blanketLandTexture && blanketTexture && blanketCS && !blanketLand.empty()) {
		if (a_worldspace != blanketWorldspace) {
			std::fill(blanketOwner.begin(), blanketOwner.end(), std::array<int32_t, 2>{ std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min() });
			blanketWorldspace = a_worldspace;
		}

		blanketCentre = a_position;
		blanketMinX = FloorDiv(a_position.x, kBlanketCell) - kBlanketTexels / 2;
		blanketMinY = FloorDiv(a_position.y, kBlanketCell) - kBlanketTexels / 2;

		uint32_t landBudget = kBlanketLandBudget;
		std::array<bool, kBlanketTexels> dirtyRows{};
		bool capPending = false;
		bool vanillaSnow = false;
		std::vector<BlanketRequest> requests;
		{
			std::scoped_lock lock(stampLock);
			for (const auto& result : blanketResults) {
				const size_t index = static_cast<size_t>(result.y & (kBlanketTexels - 1)) * kBlanketTexels + static_cast<size_t>(result.x & (kBlanketTexels - 1));
				if (blanketOwner[index][0] != result.x || blanketOwner[index][1] != result.y)
					continue;
				auto& land = blanketLand[index];
				if (result.hasLand) {
					if (result.snow >= 0.0f) {
						land[0] = result.landZ;
						land[1] = result.snow;
					} else {
						land[1] = -1.0f;
						blanketRetry[index] = frameIndex + kBlanketRetryFrames;
					}
				}
				if (result.hasCap) {
					land[2] = result.cap;
					blanketCapFrame[index] = frameIndex;
				}
				dirtyRows[index / kBlanketTexels] = true;
			}
			blanketResults.clear();
		}
		float maxLand = -std::numeric_limits<float>::max();
		blanketReady = 0;
		for (int32_t sy = 0; sy < kBlanketTexels; ++sy) {
			const int32_t wy = blanketMinY + ((sy - blanketMinY) & (kBlanketTexels - 1));
			for (int32_t sx = 0; sx < kBlanketTexels; ++sx) {
				const int32_t wx = blanketMinX + ((sx - blanketMinX) & (kBlanketTexels - 1));
				const size_t index = static_cast<size_t>(sy) * kBlanketTexels + sx;
				auto& owner = blanketOwner[index];
				auto& land = blanketLand[index];
				if (owner[0] != wx || owner[1] != wy) {
					owner = { wx, wy };
					land = { 0.0f, -1.0f, 1.0f, 0.0f };
					blanketRetry[index] = 0;
					blanketCapFrame[index] = 0;
					dirtyRows[sy] = true;
				}
				if (land[1] < 0.0f) {
					if (landBudget > 0 && blanketRetry[index] <= frameIndex) {
						--landBudget;
						blanketRetry[index] = frameIndex + 4;
						requests.push_back({ wx, wy, 0.0f, true, wasActive && blanketCapFrame[index] == 0 });
					}
					continue;
				}
				capPending = capPending || blanketCapFrame[index] == 0;
				++blanketReady;
				vanillaSnow = vanillaSnow || land[1] > 0.5f;
				maxLand = std::max(maxLand, land[0]);
			}
		}

		for (int32_t row = 0; row < kBlanketTexels;) {
			if (!dirtyRows[row]) {
				++row;
				continue;
			}
			int32_t end = row + 1;
			while (end < kBlanketTexels && dirtyRows[end])
				++end;
			const D3D11_BOX box{ 0, static_cast<UINT>(row), 0, static_cast<UINT>(kBlanketTexels), static_cast<UINT>(end), 1 };
			globals::d3d::context->UpdateSubresource(blanketLandTexture->resource.get(), 0, &box, blanketLand.data() + static_cast<size_t>(row) * kBlanketTexels, kBlanketTexels * sizeof(float) * 4, 0);
			row = end;
		}

		if (wasActive) {
			constexpr uint32_t cells = kBlanketTexels * kBlanketTexels;
			uint32_t rays = 0;
			for (uint32_t index = 0; capPending && index < cells && rays < kCapRaysPerFrame; ++index) {
				if (blanketLand[index][1] >= 0.0f && blanketCapFrame[index] == 0) {
					blanketCapFrame[index] = frameIndex;
					requests.push_back({ blanketOwner[index][0], blanketOwner[index][1], blanketLand[index][0], false, true });
					++rays;
				}
			}
			for (uint32_t step = 0; step < cells && rays < kCapRaysPerFrame; ++step) {
				const uint32_t index = (blanketCapCursor + step) % cells;
				if (blanketLand[index][1] >= 0.0f && frameIndex - blanketCapFrame[index] >= kCapRefreshFrames) {
					blanketCapFrame[index] = frameIndex;
					requests.push_back({ blanketOwner[index][0], blanketOwner[index][1], blanketLand[index][0], false, true });
					++rays;
					blanketCapCursor = (index + 1) % cells;
				}
			}
		}
		{
			std::scoped_lock lock(stampLock);
			blanketRequests.swap(requests);
		}

		bool snowCoverPossible = false;
		if (blanketReady > 0 && IsSnowCoverActive()) {
			Stamp probe{};
			probe.x = a_position.x;
			probe.y = a_position.y;
			probe.landZ = maxLand;
			probe.normalZ = 1.0f;
			snowCoverPossible = SnowCoverUpperBound(probe, kBlanketCell * static_cast<float>(kBlanketTexels / 2)) > 0.0f;
		}
		blanketActive = blanketReady > 0 && (vanillaSnow || snowCoverPossible);
	}

	if (blanketActive != wasActive || (blanketActive && blanketHeight != lastHeight))
		++fieldSerial;
}

SnowDeformation::SurfaceView SnowDeformation::GetSurfaceView() const
{
	SurfaceView view{};
	if (blanketActive && blanketTexture) {
		view.blanket = blanketTexture->srv.get();
		view.blanketMinX = blanketMinX;
		view.blanketMinY = blanketMinY;
	}
	const auto& fine = levels[0];
	if (windowValid && fine.windowValid && fine.texture) {
		view.field = fine.texture->srv.get();
		view.fieldTileX = fine.windowTileX;
		view.fieldTileY = fine.windowTileY;
	}
	return view;
}

bool SnowDeformation::InBlanketRange(const RE::NiBound& a_bound) const
{
	if (!blanketActive)
		return false;
	const float reach = kBlanketFadeEnd + kBlanketCell + std::max(a_bound.radius, 0.0f);
	return std::abs(a_bound.center.x - blanketCentre.x) < reach && std::abs(a_bound.center.y - blanketCentre.y) < reach;
}

void SnowDeformation::DispatchProbes(uint32_t a_stampCount)
{
	auto& staging = probeStaging[probeWrite];
	if (!probeCS || !probeBuffer || !staging || a_stampCount == 0)
		return;

	CS_GPU_PASS("SnowDeformation::Probe");
	auto context = globals::d3d::context;
	ID3D11UnorderedAccessView* uav = probeBuffer->uav.get();
	ID3D11ShaderResourceView* field = levels[0].texture->srv.get();
	ID3D11SamplerState* sampler = fieldSampler.get();
	ID3D11ShaderResourceView* blanket = blanketActive && blanketTexture ? blanketTexture->srv.get() : nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShaderResources(0, 1, &field);
	context->CSSetShaderResources(4, 1, &blanket);
	ID3D11ShaderResourceView* selection = staticSelectionValid ? staticSelection->srv.get() : nullptr;
	context->CSSetShaderResources(7, 1, &selection);
	context->CSSetSamplers(0, 1, &sampler);
	context->CSSetShader(probeCS.get(), nullptr, 0);
	context->Dispatch((a_stampCount + 63) / 64, 1, 1);
	ID3D11ShaderResourceView* nullBlanket = nullptr;
	context->CSSetShaderResources(4, 1, &nullBlanket);
	context->CSSetShaderResources(7, 1, &nullBlanket);
	context->CopyResource(staging.get(), probeBuffer->resource.get());

	auto& frame = probeFrames[probeWrite];
	frame.owners.assign(probeOwners.begin(), probeOwners.begin() + a_stampCount);
	frame.wades.clear();
	if (staticSelectionValid) {
		for (size_t i = 0; i < a_stampCount; ++i) {
			const auto& stamp = frameStamps[i];
			if (stamp.kind == kKindWade)
				frame.wades.emplace_back(i, WadeEmitter{static_cast<float>(stamp.x), static_cast<float>(stamp.y), stamp.landZ, stamp.clearance, stamp.radius, stamp.halfWidth, stamp.forwardX, stamp.forwardY, stamp.motionX, stamp.motionY, stamp.owner, stamp.trail});
		}
	}
	frame.pending = true;
	probeWrite = (probeWrite + 1) % kProbeLatency;
}

void SnowDeformation::ReadProbes()
{
	auto context = globals::d3d::context;
	std::vector<std::pair<RE::FormID, float>> measurements;
	std::vector<std::pair<RE::FormID, float>> frameMeasurements;
	std::vector<std::pair<RE::FormID, float>> blankets;
	std::vector<std::pair<RE::FormID, float>> frameBlankets;
	for (uint32_t n = 0; n < kProbeLatency; ++n) {
		const uint32_t index = (probeWrite + n) % kProbeLatency;
		auto& frame = probeFrames[index];
		if (!frame.pending || !probeStaging[index])
			continue;

		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT result = context->Map(probeStaging[index].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (result == DXGI_ERROR_WAS_STILL_DRAWING)
			break;
		frame.pending = false;
		if (FAILED(result))
			continue;

		frameMeasurements.clear();
		frameBlankets.clear();
		const auto* depths = static_cast<const float*>(mapped.pData);
		for (size_t i = 0; i < frame.owners.size(); ++i) {
			if (depths[i] < 0.0f) continue; // GPU rejected candidate; preserve owner indexing.
			const float depth = std::isfinite(depths[i]) ? std::clamp(depths[i], 0.0f, kMaxSink) : 0.0f;
			auto found = std::find_if(frameMeasurements.begin(), frameMeasurements.end(), [&](const auto& a_entry) { return a_entry.first == frame.owners[i]; });
			if (found == frameMeasurements.end())
				frameMeasurements.emplace_back(frame.owners[i], depth);
			else
				found->second = std::max(found->second, depth);

			const float raise = std::isfinite(depths[kMaxCandidates + i]) ? std::clamp(depths[kMaxCandidates + i], 0.0f, kMaxBlanketHeight) : 0.0f;
			auto foundRaise = std::find_if(frameBlankets.begin(), frameBlankets.end(), [&](const auto& a_entry) { return a_entry.first == frame.owners[i]; });
			if (foundRaise == frameBlankets.end())
				frameBlankets.emplace_back(frame.owners[i], raise);
			else
				foundRaise->second = std::max(foundRaise->second, raise);
		}
		if (!frame.wades.empty()) {
			wadeEmitters.clear();
			for (const auto& [candidate, emitter] : frame.wades)
				if (candidate < frame.owners.size() && std::isfinite(depths[candidate]) && depths[candidate] >= 0.0f)
					wadeEmitters.push_back(emitter);
		}
		frame.wades.clear();
		context->Unmap(probeStaging[index].get(), 0);

		for (const auto& entry : frameMeasurements) {
			auto found = std::find_if(measurements.begin(), measurements.end(), [&](const auto& a_entry) { return a_entry.first == entry.first; });
			if (found == measurements.end())
				measurements.push_back(entry);
			else
				found->second = entry.second;
		}
		for (const auto& entry : frameBlankets) {
			auto found = std::find_if(blankets.begin(), blankets.end(), [&](const auto& a_entry) { return a_entry.first == entry.first; });
			if (found == blankets.end())
				blankets.push_back(entry);
			else
				found->second = entry.second;
		}
	}
	PublishMeasurements(measurements, blankets);
}

void SnowDeformation::PublishMeasurements(const std::vector<std::pair<RE::FormID, float>>& a_measurements, const std::vector<std::pair<RE::FormID, float>>& a_blankets)
{
	if (a_measurements.empty() && a_blankets.empty())
		return;
	std::scoped_lock lock(stampLock);
	for (const auto& [owner, depth] : a_measurements) {
		measuredSinks[owner] = depth;
		measuredDepth[owner] = depth;
	}
	for (const auto& [owner, raise] : a_blankets)
		measuredBlanket[owner] = { raise, gatherFrame };
	if (!a_blankets.empty())
		std::erase_if(measuredBlanket, [this](const auto& a_entry) { return gatherFrame > a_entry.second.frame + kBlanketSampleForgetFrames; });
}

float SnowDeformation::SnowCoverUpperBound(const Stamp& a_stamp, float a_reach) const
{
	const auto& snowCover = globals::features::snowCover;
	const auto& world = snowCover.wsettings;
	float map = world.mapZscale < 0.0f ? 0.0f : 1.0f;
	const float u0 = static_cast<float>(a_stamp.x - a_reach) * world.mapScale.x + world.mapOffset.x;
	const float u1 = static_cast<float>(a_stamp.x + a_reach) * world.mapScale.x + world.mapOffset.x;
	const float v0 = static_cast<float>(a_stamp.y - a_reach) * world.mapScale.y + world.mapOffset.y;
	const float v1 = static_cast<float>(a_stamp.y + a_reach) * world.mapScale.y + world.mapOffset.y;
	if (const auto value = world.mapZscale >= 0.0f ? snowCover.GetSnowMapMaximum(u0, v0, u1, v1) : std::nullopt)
		map = *value;

	const float environment = (a_stamp.landZ - snowCover.settings.SnowHeightOffset + (map - 0.5f) * world.mapZscale + snowCover.perFrame.SeasonalAltitude) /
	                          std::max(world.BlendSmoothness, 1.0f);
	const float timeSnowing = snowCover.perFrame.TimeSnowing;
	const float weather = std::clamp(timeSnowing * timeSnowing * timeSnowing * std::max(500.0f, snowCover.perFrame.SnowingDensity) / 500.0f * std::max(world.MinAngle, a_stamp.normalZ), -1.0f, 1.0f);
	const float slope = std::clamp((a_stamp.normalZ - world.MinAngle) / std::max(world.MaxAngle - world.MinAngle, 1e-4f), 0.0f, 1.0f);
	return std::clamp(std::max(environment, weather), 0.0f, 1.0f) * slope * slope * (3.0f - 2.0f * slope);
}

bool SnowDeformation::IsLandscapePass(RE::BSRenderPass* a_pass) const
{
	if (!a_pass || !a_pass->shaderProperty || !a_pass->geometry)
		return false;
	if (!a_pass->shaderProperty->flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape))
		return false;
	auto material = a_pass->shaderProperty->GetBaseMaterial();
	if (!material)
		return false;
	const auto feature = material->GetFeature();
	return feature == RE::BSShaderMaterial::Feature::kMultiTexLand || feature == RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend;
}

SnowDeformation::Layout SnowDeformation::ValidateBoundVertexShader(DrawKind a_kind)
{
	auto context = globals::d3d::context;
	ID3D11VertexShader* bound = nullptr;
	context->VSGetShader(&bound, nullptr, nullptr);
	if (bound)
		bound->Release();
	if (!bound)
		return Layout::Invalid;

	const bool lighting = a_kind == DrawKind::Lighting;
	auto& cache = lighting ? lightingLayouts : depthLayouts;
	const bool vr = globals::game::isVR;
	const auto layout = lighting ? (vr ? std::span<const ExpectedElement>(kLightingLayoutVR) : std::span<const ExpectedElement>(kLightingLayout)) :
	                               (vr ? std::span<const ExpectedElement>(kDepthLayoutVR) : std::span<const ExpectedElement>(kDepthLayout));
	const auto& terrainBlending = globals::features::terrainBlending;
	allowedShaderCount = 0;

	auto validate = [&](ID3D11VertexShader* a_shader) -> Layout {
		if (a_kind == DrawKind::Depth && terrainBlending.loaded && a_shader == terrainBlending.terrainOffsetVertexShader.get())
			return Layout::Valid;

		const RE::BSGraphics::VertexShader* source = nullptr;
		auto vanilla = *globals::game::currentVertexShader;
		if (vanilla && reinterpret_cast<ID3D11VertexShader*>(vanilla->shader) == a_shader) {
			source = vanilla;
		} else if (auto state = globals::state; state->currentShader) {
			auto replacement = globals::shaderCache->GetVertexShader(*state->currentShader, state->modifiedVertexDescriptor);
			if (replacement && reinterpret_cast<ID3D11VertexShader*>(replacement->shader) == a_shader)
				source = replacement;
		}
		if (!source || source->byteCodeSize < 20)
			return Layout::Unknown;

		uint64_t checksum[2] = {};
		std::memcpy(checksum, source->rawBytecode + 4, sizeof(checksum));
		const uint64_t key = checksum[0] ^ (checksum[1] * 0x9E3779B97F4A7C15ull);
		if (auto found = cache.find(key); found != cache.end())
			return found->second;

		const bool stockDepth = vr && !lighting && MatchesLayout(source->rawBytecode, source->byteCodeSize, kDepthLayoutVRStock);
		const Layout result = stockDepth || MatchesLayout(source->rawBytecode, source->byteCodeSize, layout) ? Layout::Valid : Layout::Invalid;
		cache.emplace(key, result);
		if (result == Layout::Invalid)
			logger::info("[SnowDeformation] {} vertex shader {:X} does not have the landscape output layout; its draws are not displaced", lighting ? "Lighting" : "Depth", source->id);
		return result;
	};

	auto allow = [&](ID3D11VertexShader* a_shader) {
		if (allowedShaderCount < allowedShaders.size())
			allowedShaders[allowedShaderCount++] = a_shader;
	};

	Layout result = validate(bound);
	if (result == Layout::Valid)
		allow(bound);
	if (result == Layout::Valid && a_kind == DrawKind::Depth && terrainBlending.loaded && terrainBlending.settings.Enabled) {
		auto vanilla = *globals::game::currentVertexShader;
		auto vanillaShader = vanilla ? reinterpret_cast<ID3D11VertexShader*>(vanilla->shader) : nullptr;
		if (!vanillaShader) {
			result = Layout::Invalid;
		} else if (vanillaShader != bound) {
			result = validate(vanillaShader);
			if (result == Layout::Valid)
				allow(vanillaShader);
		}
		if (result == Layout::Valid && terrainBlending.terrainOffsetVertexShader && terrainBlending.terrainOffsetVertexShader.get() != bound)
			allow(terrainBlending.terrainOffsetVertexShader.get());
	}
	if (result != Layout::Valid)
		allowedShaderCount = 0;
	return result;
}

bool SnowDeformation::PrepareCamera(DrawKind a_kind, bool a_clamped)
{
	const auto& frameBuffer = globals::game::frameBufferCached;
	const auto& viewProj = frameBuffer.GetCameraViewProj();
	const auto& posAdjust = frameBuffer.GetCameraPosAdjust();

	CameraKey key{};
	std::memcpy(key.viewProj.data(), &viewProj, sizeof(key.viewProj));
	key.posAdjust = { posAdjust.x, posAdjust.y, posAdjust.z, 0.0f };
	if (globals::game::isVR && a_kind != DrawKind::Shadow) {
		const auto& viewProjRight = frameBuffer.GetCameraViewProj(1);
		const auto& posAdjustRight = frameBuffer.GetCameraPosAdjust(1);
		std::memcpy(key.viewProjRight.data(), &viewProjRight, sizeof(key.viewProjRight));
		key.posAdjustRight = { posAdjustRight.x, posAdjustRight.y, posAdjustRight.z, 0.0f };
	} else {
		key.viewProjRight = key.viewProj;
		key.posAdjustRight = key.posAdjust;
	}
	const auto sameView = [](const CameraKey& a_left, const CameraKey& a_right) {
		return std::memcmp(a_left.viewProj.data(), a_right.viewProj.data(), sizeof(a_left.viewProj)) == 0 &&
		       std::memcmp(a_left.viewProjRight.data(), a_right.viewProjRight.data(), sizeof(a_left.viewProjRight)) == 0 &&
		       a_left.posAdjust.x == a_right.posAdjust.x && a_left.posAdjust.y == a_right.posAdjust.y && a_left.posAdjust.z == a_right.posAdjust.z &&
		       a_left.posAdjustRight.x == a_right.posAdjustRight.x && a_left.posAdjustRight.y == a_right.posAdjustRight.y && a_left.posAdjustRight.z == a_right.posAdjustRight.z;
	};
	key.serial = fieldSerial;
	key.clamped = a_clamped;
	key.shadow = a_kind == DrawKind::Shadow;
	key.valid = true;

	const auto m = [&](int a_row, int a_column) { return static_cast<double>(key.viewProj[a_row * 4 + a_column]); };
	const bool perspective = std::abs(m(3, 0)) > 1e-6 || std::abs(m(3, 1)) > 1e-6 || std::abs(m(3, 2)) > 1e-6;
	if (!perspective && a_kind != DrawKind::Shadow)
		return false;

	if (a_kind != DrawKind::Shadow) {
		if (!mainCamera.valid) {
			if (a_kind != DrawKind::Depth)
				return false;
			mainCamera = key;
			mainPosAdjust = { key.posAdjust.x, key.posAdjust.y, key.posAdjust.z };
			const float renderHeight = Util::ConvertToDynamic({ 0.0f, static_cast<float>(globals::game::graphicsState->screenHeight) }).y;
			mainPixelScale = static_cast<float>(std::sqrt(m(1, 0) * m(1, 0) + m(1, 1) * m(1, 1) + m(1, 2) * m(1, 2))) * 0.5f * renderHeight;
		} else if (!sameView(mainCamera, key)) {
			return false;
		}
	}

	if (boundCamera.valid && boundCamera.serial == key.serial && boundCamera.clamped == key.clamped && boundCamera.shadow == key.shadow && sameView(boundCamera, key))
		return true;

	const auto& fine = levels[0];
	const auto& coarse = levels[1];
	const double originX = static_cast<double>(fine.windowTileX) * fine.tileSize;
	const double originY = static_cast<double>(fine.windowTileY) * fine.tileSize;
	const double coarseOriginX = static_cast<double>(coarse.windowTileX) * coarse.tileSize;
	const double coarseOriginY = static_cast<double>(coarse.windowTileY) * coarse.tileSize;
	const float maxBound = std::max(fine.maxBound, coarse.maxBound);

	const int thirdRow = perspective ? 3 : 2;
	struct EyeBlock
	{
		PackedFloat4 inverseRow0, inverseRow1, inverseRow2, translation, depthColumn, windowOffset, eyePosition;
	};
	const auto buildEye = [&](const std::array<float, 16>& a_viewProj, const PackedFloat4& a_posAdjust, EyeBlock& a_block) {
		const auto e = [&](int a_row, int a_column) { return static_cast<double>(a_viewProj[a_row * 4 + a_column]); };
		std::array<std::array<double, 4>, 3> rows{};
		for (int column = 0; column < 4; ++column) {
			rows[0][column] = e(0, column);
			rows[1][column] = e(1, column);
			rows[2][column] = e(thirdRow, column);
		}
		std::array<std::array<double, 3>, 3> inverse{};
		if (!InvertRows(rows, inverse))
			return false;
		a_block.inverseRow0 = { static_cast<float>(inverse[0][0]), static_cast<float>(inverse[0][1]), static_cast<float>(inverse[0][2]), 0.0f };
		a_block.inverseRow1 = { static_cast<float>(inverse[1][0]), static_cast<float>(inverse[1][1]), static_cast<float>(inverse[1][2]), 0.0f };
		a_block.inverseRow2 = { static_cast<float>(inverse[2][0]), static_cast<float>(inverse[2][1]), static_cast<float>(inverse[2][2]), 0.0f };
		a_block.translation = { static_cast<float>(rows[0][3]), static_cast<float>(rows[1][3]), static_cast<float>(rows[2][3]), perspective ? 1.0f : 0.0f };
		a_block.depthColumn = { static_cast<float>(e(0, 2)), static_cast<float>(e(1, 2)), static_cast<float>(e(2, 2)), static_cast<float>(e(3, 2)) };
		a_block.windowOffset = { static_cast<float>(static_cast<double>(a_posAdjust.x) - originX), static_cast<float>(static_cast<double>(a_posAdjust.y) - originY), fine.tileSize, 1.0f / fine.tileSize };
		a_block.eyePosition = { mainPosAdjust.x - a_posAdjust.x, mainPosAdjust.y - a_posAdjust.y, mainPosAdjust.z - a_posAdjust.z, 0.0f };
		return true;
	};
	EyeBlock leftEye{};
	EyeBlock rightEye{};
	if (!buildEye(key.viewProj, key.posAdjust, leftEye))
		return false;
	if (!buildEye(key.viewProjRight, key.posAdjustRight, rightEye))
		return false;

	DrawParams params{};
	params.InverseRow0 = leftEye.inverseRow0;
	params.InverseRow1 = leftEye.inverseRow1;
	params.InverseRow2 = leftEye.inverseRow2;
	params.Translation = leftEye.translation;
	params.DepthColumn = leftEye.depthColumn;
	params.WindowOffset = leftEye.windowOffset;
	params.EyePosition = leftEye.eyePosition;
	params.InverseRow0R = rightEye.inverseRow0;
	params.InverseRow1R = rightEye.inverseRow1;
	params.InverseRow2R = rightEye.inverseRow2;
	params.TranslationR = rightEye.translation;
	params.DepthColumnR = rightEye.depthColumn;
	params.WindowOffsetR = rightEye.windowOffset;
	params.EyePositionR = rightEye.eyePosition;
	params.FieldParams = { 1.0f / fine.cellSize, static_cast<float>((static_cast<uint32_t>(fine.windowTileX) & (kSlots - 1)) * kTileTexels),
		static_cast<float>((static_cast<uint32_t>(fine.windowTileY) & (kSlots - 1)) * kTileTexels), 1.0f / static_cast<float>(kTexels) };
	params.FadeParams = { fine.tileSize * 0.5f, fine.fadeStart, 1.0f / (fine.fadeEnd - fine.fadeStart), 2.0f * fine.cellSize };
	const float spacingScale = a_kind == DrawKind::Shadow ? 2.0f : 1.0f;
	params.TessParams = { kMaxTessellation, 1.0f / (kMinSpacing * spacingScale), 1.0f / kDetailDistance, kMinNormalZ };
	params.DetailParams = { mainPixelScale, 1.0f / (std::clamp(settings.TrianglePixels, 2.0f, 32.0f) * spacingScale), 1.0f / kAmplitudePixels, 0.0f };
	const bool blanket = blanketActive;
	params.RangeParams = { maxBound, std::max(maxBound + (blanket ? blanketHeight : 0.0f), staticReady ? kMaxBlanketHeight + 16.0f : 0.0f), a_clamped ? 1.0f : 0.0f, 1.0f / kBoundDepth };
	const double blanketPeriod = static_cast<double>(kBlanketTexels);
	const double blanketOffsetX = std::fmod(originX / kBlanketCell, blanketPeriod);
	const double blanketOffsetY = std::fmod(originY / kBlanketCell, blanketPeriod);
	params.BlanketParams = { static_cast<float>(blanketOffsetX < 0.0 ? blanketOffsetX + blanketPeriod : blanketOffsetX),
		static_cast<float>(blanketOffsetY < 0.0 ? blanketOffsetY + blanketPeriod : blanketOffsetY), blanket ? 1.0f : 0.0f, 1.0f / (kBlanketSpacing * spacingScale) };
	params.BlanketWindow = { static_cast<float>(static_cast<double>(blanketMinX) * kBlanketCell - originX), static_cast<float>(static_cast<double>(blanketMinY) * kBlanketCell - originY), 0.0f, 0.0f };
	params.SlotParams[0] = static_cast<int32_t>(static_cast<uint32_t>(fine.windowTileX) & (kSlots - 1));
	params.SlotParams[1] = static_cast<int32_t>(static_cast<uint32_t>(fine.windowTileY) & (kSlots - 1));
	params.SlotParams[2] = kWindowTiles;
	params.SlotParams[3] = static_cast<int32_t>(kSlots - 1);
	params.WindowOffset1 = { static_cast<float>(originX - coarseOriginX), static_cast<float>(originY - coarseOriginY), coarse.tileSize, 1.0f / coarse.tileSize };
	params.FieldParams1 = { 1.0f / coarse.cellSize, static_cast<float>((static_cast<uint32_t>(coarse.windowTileX) & (kSlots - 1)) * kTileTexels),
		static_cast<float>((static_cast<uint32_t>(coarse.windowTileY) & (kSlots - 1)) * kTileTexels), 2.0f * coarse.cellSize };
	params.FadeParams1 = { coarse.tileSize * 0.5f, coarse.fadeStart, 1.0f / (coarse.fadeEnd - coarse.fadeStart), coarse.windowValid ? 1.0f : 0.0f };
	params.SlotParams1[0] = static_cast<int32_t>(static_cast<uint32_t>(coarse.windowTileX) & (kSlots - 1));
	params.SlotParams1[1] = static_cast<int32_t>(static_cast<uint32_t>(coarse.windowTileY) & (kSlots - 1));
	params.SlotParams1[2] = kWindowTiles;
	params.SlotParams1[3] = static_cast<int32_t>(kSlots - 1);
	drawConstants->Update(params);
	UpdateStaticDrawConstants();

	boundCamera = key;
	return true;
}

void SnowDeformation::BeginLandscapeDraw(RE::BSRenderPass* a_pass, DrawKind a_kind)
{
	if (drawActive)
		EndLandscapeDraw();
	if (Util::PrecipitationCapture::currentPurpose == Util::PrecipitationCapture::Purpose::SnowSurface || shaderCompileFailed || !windowValid)
		return;
	if (!IsLandscapePass(a_pass) && BeginStaticDraw(a_pass, a_kind))
		return;

	const bool learnLayout = a_kind == DrawKind::Lighting && !lightingLayoutSeen;
	const bool displacing = levels[0].anyActive || levels[1].anyActive || blanketActive;
	if (!displacing && !learnLayout)
		return;

	auto state = globals::state;
	if (state->isMapMenuOpen || !lightingHS || !depthHS || !lightingDS || !depthDS)
		return;

	if (!IsLandscapePass(a_pass)) {
		if (a_kind == DrawKind::Lighting && displacing && BeginDecalDraw(a_pass)) {
			activeKind = DrawKind::Decal;
			activeGeometry = a_pass->geometry;
			drawActive = true;
		}
		return;
	}

	switch (a_kind) {
	case DrawKind::Lighting:
		{
			const bool routed = displacing && !IsReflectionPass() && prepassRouted.contains(a_pass->geometry) && !prepassRejected.contains(a_pass->geometry);
			if (!routed && lightingLayoutSeen)
				return;
			const Layout layout = ValidateBoundVertexShader(DrawKind::Lighting);
			if (layout == Layout::Valid)
				lightingLayoutSeen = true;
			if (!routed)
				return;
			if (layout != Layout::Valid) {
				debug.layoutRejects++;
				BlockLighting(a_pass->geometry);
				return;
			}
			if (!PrepareCamera(DrawKind::Lighting, false)) {
				debug.skippedDraws++;
				return;
			}
			debug.lightingDraws++;
			break;
		}
	case DrawKind::Depth:
		{
			if (!inZPrepass || !lightingLayoutSeen || IsReflectionPass() || state->currentShader == nullptr ||
				state->currentShader->shaderType.get() != RE::BSShader::Type::Utility || !IsCameraDepthTechnique(state->modifiedVertexDescriptor))
				return;
			if (IsLightingBlocked(a_pass->geometry) || !(OverlapsActivity(a_pass->geometry->worldBound) || InBlanketRange(a_pass->geometry->worldBound)))
				return;
			if (ValidateBoundVertexShader(DrawKind::Depth) != Layout::Valid) {
				debug.layoutRejects++;
				return;
			}
			if (!PrepareCamera(DrawKind::Depth, false)) {
				debug.skippedDraws++;
				return;
			}
			debug.depthDraws++;
			break;
		}
	case DrawKind::Shadow:
		{
			if (!settings.DisplaceShadows || state->currentShader == nullptr || state->currentShader->shaderType.get() != RE::BSShader::Type::Utility ||
				!IsShadowTechnique(state->modifiedVertexDescriptor))
				return;
			if (!(OverlapsActivity(a_pass->geometry->worldBound) || InBlanketRange(a_pass->geometry->worldBound)))
				return;
			if (ValidateBoundVertexShader(DrawKind::Shadow) != Layout::Valid) {
				debug.layoutRejects++;
				return;
			}
			const bool clamped = (state->modifiedVertexDescriptor & static_cast<uint32_t>(RE::BSUtilityShader::Flags::RenderShadowmapClamped)) != 0;
			if (!PrepareCamera(DrawKind::Shadow, clamped)) {
				debug.skippedDraws++;
				return;
			}
			debug.shadowDraws++;
			break;
		}
	}

	activeKind = a_kind;
	activeGeometry = a_pass->geometry;
	activeHS = a_kind == DrawKind::Lighting ? lightingHS.get() : depthHS.get();
	activeDS = a_kind == DrawKind::Lighting ? lightingDS.get() : depthDS.get();
	drawActive = true;
}

bool SnowDeformation::BeginDecalDraw(RE::BSRenderPass* a_pass)
{
	auto property = a_pass->shaderProperty;
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	if (!property || !property->flags.any(Flag::kDecal, Flag::kDynamicDecal) || IsReflectionPass())
		return false;
	{
		std::scoped_lock lock(decalLock);
		if (!decalGeometries.contains(a_pass->geometry))
			return false;
	}
	const auto& bound = a_pass->geometry->worldBound;
	if (!(OverlapsActivity(bound) || InBlanketRange(bound)))
		return false;

	ID3D11VertexShader* vertexShader = nullptr;
	globals::d3d::context->VSGetShader(&vertexShader, nullptr, nullptr);
	if (vertexShader)
		vertexShader->Release();
	const DecalShaders* shaders = vertexShader ? DecalShadersFor(vertexShader) : nullptr;
	if (!shaders) {
		debug.layoutRejects++;
		return false;
	}
	if (!PrepareCamera(DrawKind::Decal, false)) {
		debug.skippedDraws++;
		return false;
	}
	allowedShaderCount = 0;
	allowedShaders[allowedShaderCount++] = vertexShader;
	activeHS = shaders->hs.get();
	activeDS = shaders->ds.get();
	debug.decalDraws++;
	return true;
}

const SnowDeformation::DecalShaders* SnowDeformation::DecalShadersFor(ID3D11VertexShader* a_bound, bool a_static, bool a_lighting)
{
	const RE::BSGraphics::VertexShader* source = nullptr;
	auto vanilla = *globals::game::currentVertexShader;
	if (vanilla && reinterpret_cast<ID3D11VertexShader*>(vanilla->shader) == a_bound) {
		source = vanilla;
	} else if (auto state = globals::state; state->currentShader) {
		auto replacement = globals::shaderCache->GetVertexShader(*state->currentShader, state->modifiedVertexDescriptor);
		if (replacement && reinterpret_cast<ID3D11VertexShader*>(replacement->shader) == a_bound)
			source = replacement;
	}
	return DecalShadersForSource(source,a_static,a_lighting);
}

const SnowDeformation::DecalShaders* SnowDeformation::DecalShadersForSource(const RE::BSGraphics::VertexShader* source, bool a_static, bool a_lighting)
{
	if (!source || source->byteCodeSize < 20)
		return nullptr;

	uint64_t checksum[2] = {};
	std::memcpy(checksum, source->rawBytecode + 4, sizeof(checksum));
	const uint64_t key = checksum[0] ^ (checksum[1] * 0x9E3779B97F4A7C15ull) ^ (a_static && a_lighting ? 0xB472BAE51D9C14F3ull : 0ull);
	auto& shaderMap = a_static ? staticShaders : decalShaders;
	auto found = shaderMap.find(key);
	if (found != shaderMap.end())
		return found->second.failed ? nullptr : &found->second;

	auto& entry = shaderMap[key];
	std::vector<ParsedElement> elements;
	std::string layout, outLayout, fields, world, worldPosition;
	bool hasDistances = false;
	if (!ParseLayout(source->rawBytecode, source->byteCodeSize, elements) || !GenerateDecalLayout(elements, layout, outLayout, fields, world, worldPosition, hasDistances, a_static, a_lighting) || (globals::game::isVR && worldPosition.empty())) {
		entry.failed = true;
		logger::info("[SnowDeformation] Decal vertex shader {:X} has no usable output layout; its decals stay undisplaced", source->id);
		return nullptr;
	}
	if (world.empty())
		world = " ";
	std::vector<std::pair<const char*, const char*>> defines{ { "SD_LAYOUT", layout.c_str() }, { "SD_OUT_LAYOUT", outLayout.c_str() }, { "SD_FIELDS", fields.c_str() }, { "SD_WORLD", world.c_str() } };
	if (!worldPosition.empty())
		defines.push_back({ "SD_WORLD_POSITION", worldPosition.c_str() });
	if (hasDistances)
		defines.push_back({ "SD_CLIPCULL", "1" });
	if (globals::game::isVR)
		defines.push_back({ "VR", "" });
	if (a_static)
		defines.push_back({ "SD_STATIC", "1" });
	if (a_static && a_lighting)
		defines.push_back({ "SD_STATIC_HISTORY", "1" });
	if (a_static) {
		const auto hsBlob = Util::CompileShaderBlob(L"Data\\Shaders\\SnowDeformation\\SnowDeformationHS.hlsl", defines, "hs_5_0");
		const auto dsBlob = Util::CompileShaderBlob(L"Data\\Shaders\\SnowDeformation\\SnowDeformationDecalDS.hlsl", defines, "ds_5_0");
		std::vector<ParsedElement> generated;
		if (hsBlob && dsBlob && ParseLayout(dsBlob->GetBufferPointer(), dsBlob->GetBufferSize(), generated) && SameSignature(elements, generated)) {
			auto* device = globals::d3d::device;
			if (SUCCEEDED(device->CreateHullShader(hsBlob->GetBufferPointer(), hsBlob->GetBufferSize(), nullptr, entry.hs.put())) &&
				SUCCEEDED(device->CreateDomainShader(dsBlob->GetBufferPointer(), dsBlob->GetBufferSize(), nullptr, entry.ds.put())))
				entry.domainBytecode = dsBlob;
		}
	} else {
		entry.hs.attach(static_cast<ID3D11HullShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationHS.hlsl", defines, "hs_5_0")));
		entry.ds.attach(static_cast<ID3D11DomainShader*>(Util::CompileShader(L"Data\\Shaders\\SnowDeformation\\SnowDeformationDecalDS.hlsl", defines, "ds_5_0")));
	}
	entry.failed = !entry.hs || !entry.ds || (a_static && !entry.domainBytecode);
	if (entry.failed) {
		entry.hs = nullptr;
		entry.ds = nullptr;
		logger::error("[SnowDeformation] Decal displacement shaders failed to compile for vertex shader {:X}", source->id);
		return nullptr;
	}
	return &entry;
}

bool SnowDeformation::IsDrawVertexShaderValid() const
{
	ID3D11VertexShader* bound = nullptr;
	globals::d3d::context->VSGetShader(&bound, nullptr, nullptr);
	if (bound)
		bound->Release();
	if (!bound)
		return false;
	for (uint32_t i = 0; i < allowedShaderCount; ++i) {
		if (allowedShaders[i] == bound)
			return true;
	}
	return false;
}

bool SnowDeformation::IsLightingBlocked(const RE::BSGeometry* a_geometry) const
{
	const auto found = lightingRejected.find(a_geometry);
	return found != lightingRejected.end() && frameIndex < found->second;
}

void SnowDeformation::BlockLighting(const RE::BSGeometry* a_geometry)
{
	if (lightingRejected.size() > 1024) {
		for (auto it = lightingRejected.begin(); it != lightingRejected.end();)
			it = frameIndex >= it->second ? lightingRejected.erase(it) : std::next(it);
	}
	lightingRejected[a_geometry] = frameIndex + 120;
}

void SnowDeformation::ApplyDrawState()
{
	if (Util::PrecipitationCapture::currentPurpose == Util::PrecipitationCapture::Purpose::SnowSurface && staticCaptureMode == 3) {
		ApplyClassifiedCaptureDraw();
		return;
	}
	if (!drawActive)
		return;

	auto context = globals::d3d::context;
	if (ShadowStateTopology() != REX::W32::D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST || !IsDrawVertexShaderValid()) {
		debug.layoutRejects++;
		if (activeKind == DrawKind::Depth)
			prepassRejected.insert(activeGeometry);
		else if (activeKind == DrawKind::Lighting)
			BlockLighting(activeGeometry);
		EndLandscapeDraw();
		return;
	}
	if (activeKind == DrawKind::Depth) {
		if (staticDraw) {
			staticPrepassRouted.insert(activeGeometry);
			++debug.staticDepthDraws;
		} else
			prepassRouted.insert(activeGeometry);
	}

	if (!staticDraw && globals::game::isVR && activeKind != DrawKind::Lighting && activeKind != DrawKind::Decal) {
		// Terrain Blending re-draws terrain with the engine's own vertex shader, whose outputs sit in a different register order.
		ID3D11VertexShader* bound = nullptr;
		context->VSGetShader(&bound, nullptr, nullptr);
		if (bound)
			bound->Release();
		const auto vanilla = *globals::game::currentVertexShader;
		if (bound && vanilla && bound == reinterpret_cast<ID3D11VertexShader*>(vanilla->shader)) {
			activeHS = depthHSStock.get();
			activeDS = depthDSStock.get();
		}
	}

	ID3D11Buffer* constants = drawConstants->CB();
	ID3D11ShaderResourceView* blanket = blanketTexture ? blanketTexture->srv.get() : nullptr;
	ID3D11ShaderResourceView* hullResources[5] = { nullptr, levels[0].activityTexture->srv.get(), blanket, nullptr, levels[1].activityTexture->srv.get() };
	ID3D11ShaderResourceView* domainResources[5] = { levels[0].texture->srv.get(), levels[0].activityTexture->srv.get(), blanket, levels[1].texture->srv.get(), levels[1].activityTexture->srv.get() };
	ID3D11SamplerState* sampler = fieldSampler.get();

	if (globals::game::isVR) {
		ID3D11Buffer* vrValues = nullptr;
		context->VSGetConstantBuffers(kVRValuesSlot, 1, &vrValues);
		context->HSSetConstantBuffers(kVRValuesSlot, 1, &vrValues);
		context->DSSetConstantBuffers(kVRValuesSlot, 1, &vrValues);
		if (vrValues)
			vrValues->Release();
	}
	context->HSSetConstantBuffers(0, 1, &constants);
	context->HSSetShaderResources(0, 5, hullResources);
	context->HSSetSamplers(0, 1, &sampler);
	context->DSSetConstantBuffers(0, 1, &constants);
	context->DSSetShaderResources(0, 5, domainResources);
	context->DSSetSamplers(0, 1, &sampler);
	BindStaticDrawResources();
	if (staticDraw && activeKind == DrawKind::Lighting)
		++debug.staticLightingDraws;
	context->HSSetShader(activeHS, nullptr, 0);
	context->DSSetShader(activeDS, nullptr, 0);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
	stagesBound = true;
}

void SnowDeformation::EndLandscapeDraw()
{
	if (!drawActive)
		return;
	drawActive = false;
	staticDraw = false;
	activeGeometry = nullptr;
	activeHS = nullptr;
	activeDS = nullptr;
	if (!stagesBound)
		return;
	stagesBound = false;

	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* nullViews[5] = {};
	ID3D11Buffer* nullBuffers[1] = {};
	ID3D11SamplerState* nullSampler = nullptr;
	context->HSSetShader(nullptr, nullptr, 0);
	context->DSSetShader(nullptr, nullptr, 0);
	context->HSSetShaderResources(0, 5, nullViews);
	context->DSSetShaderResources(0, 5, nullViews);
	context->HSSetShaderResources(5, 5, nullViews);
	context->DSSetShaderResources(5, 5, nullViews);
	context->HSSetShaderResources(10, 1, nullViews);
	context->HSSetShaderResources(17, 1, nullViews);
	context->DSSetShaderResources(10, 4, nullViews);
	context->DSSetShaderResources(14, 3, nullViews);
	context->HSSetConstantBuffers(1, 1, nullBuffers);
	context->DSSetConstantBuffers(1, 1, nullBuffers);
	context->HSSetConstantBuffers(0, 1, nullBuffers);
	context->DSSetConstantBuffers(0, 1, nullBuffers);
	if (globals::game::isVR) {
		context->HSSetConstantBuffers(kVRValuesSlot, 1, nullBuffers);
		context->DSSetConstantBuffers(kVRValuesSlot, 1, nullBuffers);
	}
	context->HSSetSamplers(0, 1, &nullSampler);
	context->DSSetSamplers(0, 1, &nullSampler);
	context->IASetPrimitiveTopology(static_cast<D3D11_PRIMITIVE_TOPOLOGY>(ShadowStateTopology()));
}

void SnowDeformation::UpdateFieldOnce()
{
	if (fieldUpdated)
		return;
	fieldUpdated = true;
	++frameIndex;
	staticFrameRoutes.clear();
	staticFrameVariants.clear();
	{ std::scoped_lock lock(staticPassLock); const auto frame=globals::state->frameCount; std::erase_if(staticPassPlans,[frame](const auto& item){return item.second.frame!=frame;}); }
	std::erase_if(staticLightingSeen, [this](const auto& entry) { return frameIndex > entry.second.frame + 1; });
	UpdateField();
	if (staticSnapshotFrame != frameIndex) {
		staticReady = false;
		staticHistoryValid = false;
		staticGatherReady.store(false, std::memory_order_relaxed);
	}
}

void SnowDeformation::EarlyPrepass()
{
	UpdateFieldOnce();
}

void SnowDeformation::Prepass()
{
	auto state = globals::state;
	if (!windowValid || state->isMapMenuOpen || !state->sharedDataCB || !state->featureDataCB)
		return;

	auto snapshot = [](ID3D11Buffer* a_source, winrt::com_ptr<ID3D11Buffer>& a_target, const char* a_name) {
		D3D11_BUFFER_DESC desc{};
		a_source->GetDesc(&desc);
		if (a_target) {
			D3D11_BUFFER_DESC existing{};
			a_target->GetDesc(&existing);
			if (existing.ByteWidth != desc.ByteWidth)
				a_target = nullptr;
		}
		if (!a_target) {
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			desc.CPUAccessFlags = 0;
			desc.MiscFlags = 0;
			desc.StructureByteStride = 0;
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, nullptr, a_target.put())))
				return false;
			Util::SetResourceName(a_target.get(), a_name);
		}
		globals::d3d::context->CopyResource(a_target.get(), a_source);
		return true;
	};

	snapshotValid = snapshot(state->sharedDataCB->CB(), sharedSnapshot, "SnowDeformation::SharedDataSnapshot") &&
	                snapshot(state->featureDataCB->CB(), featureSnapshot, "SnowDeformation::FeatureDataSnapshot");
	snapshotEye = Util::GetEyePosition(0);
	if (staticCapturePending && !staticCaptures[1 - staticCaptureIndex].ready) {
		auto& capture = staticCaptures[1 - staticCaptureIndex];
		capture.eye = snapshotEye;
		capture.ready = snapshotValid;
		if (!snapshotValid) {
			staticCapturePending = false;
			staticCaptureDirty.store(true, std::memory_order_release);
		}
	}
}

void SnowDeformation::GameLoaded()
{
	loadClearField.store(true, std::memory_order_relaxed);
	loadClearMotion.store(true, std::memory_order_relaxed);
}

void SnowDeformation::Reset()
{
	EndLandscapeDraw();
	inZPrepass = false;
	fieldUpdated = false;
}

void SnowDeformation::Hooks::BSLightingShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	globals::features::snowDeformation.BeginLandscapeDraw(Pass, DrawKind::Lighting);
}

void SnowDeformation::Hooks::BSLightingShader_RestoreGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::snowDeformation.EndLandscapeDraw();
	func(This, Pass, RenderFlags);
}

void SnowDeformation::Hooks::BSUtilityShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	auto& singleton = globals::features::snowDeformation;
	if (Util::PrecipitationCapture::currentPurpose == Util::PrecipitationCapture::Purpose::SnowSurface && singleton.staticCaptureMode == 3) {
		singleton.RestoreClassifiedCaptureDraw();
		singleton.staticCaptureDrawPass = Pass;
		return;
	}
	singleton.BeginLandscapeDraw(Pass, singleton.inZPrepass ? DrawKind::Depth : DrawKind::Shadow);
}

void SnowDeformation::Hooks::BSUtilityShader_RestoreGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::snowDeformation.RestoreClassifiedCaptureDraw();
	globals::features::snowDeformation.staticCaptureDrawPass = nullptr;
	globals::features::snowDeformation.EndLandscapeDraw();
	func(This, Pass, RenderFlags);
}

void SnowDeformation::Hooks::Main_RenderDepth::thunk(bool a1, bool a2)
{
	auto& singleton = globals::features::snowDeformation;
	singleton.EndLandscapeDraw();
	singleton.prepassRouted.clear();
	singleton.staticPrepassRouted.clear();
	singleton.prepassRejected.clear();
	singleton.mainCamera.valid = false;
	singleton.inZPrepass = true;
	func(a1, a2);
	singleton.inZPrepass = false;
	singleton.EndLandscapeDraw();
}

void SnowDeformation::Hooks::Main_Update::thunk()
{
	func();
	globals::features::snowDeformation.GatherStamps();
}

template <class T>
RE::Projectile::ImpactData* SnowDeformation::Hooks::Projectile_AddImpact<T>::thunk(RE::Projectile* a_projectile, RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity, RE::hkpCollidable* a_collidable, int32_t a_arg6, uint32_t a_arg7)
{
	auto& singleton = globals::features::snowDeformation;
	if (a_projectile && singleton.gatherEnabled.load(std::memory_order_relaxed)) {
		auto spell = a_projectile->GetProjectileRuntimeData().spell;
		uint8_t element = 0;
		if (ClassifyElement(spell, element) && !a_projectile->GetProjectileRuntimeData().explosion) {
			ImpactEvent event{};
			event.kind = kImpactProjectile;
			event.element = element;
			event.voice = spell->GetSpellType() == RE::MagicSystem::SpellType::kVoicePower;
			event.position = a_position;
			event.direction = a_velocity;
			event.source = a_projectile->GetFormID();
			event.space = SpaceOf(a_projectile);
			singleton.QueueImpact(event);
		}
	}
	return func(a_projectile, a_ref, a_position, a_velocity, a_collidable, a_arg6, a_arg7);
}

void SnowDeformation::Hooks::Explosion_Initialize::thunk(RE::Explosion* a_explosion)
{
	func(a_explosion);
	auto& singleton = globals::features::snowDeformation;
	if (!a_explosion || !singleton.gatherEnabled.load(std::memory_order_relaxed))
		return;
	auto object = a_explosion->GetBaseObject();
	auto base = object ? object->As<RE::BGSExplosion>() : nullptr;
	if (!base)
		return;
	const auto& data = a_explosion->GetExplosionRuntimeData();
	uint8_t element = 0;
	RE::MagicItem* magic = data.magicCaster ? data.magicCaster->currentSpell : nullptr;
	if (!ClassifyElement(magic, element) && base->data.damage <= 0.0f && base->data.force <= 0.0f)
		return;
	ImpactEvent event{};
	event.kind = kImpactExplosion;
	event.element = element;
	event.position = a_explosion->GetPosition();
	event.direction = RE::NiPoint3(-data.negativeVelocity.x, -data.negativeVelocity.y, -data.negativeVelocity.z);
	event.source = a_explosion->GetFormID();
	event.space = SpaceOf(a_explosion);
	event.radius = data.radius > 0.0f ? data.radius : base->data.radius;
	singleton.QueueImpact(event);
}

void SnowDeformation::Hooks::BSTempEffectGeometryDecal_Initialize::thunk(RE::BSTempEffectGeometryDecal* a_decal)
{
	func(a_decal);
	globals::features::snowDeformation.RegisterDecal(a_decal);
}

void SnowDeformation::RegisterDecal(RE::BSTempEffectGeometryDecal* a_decal)
{
	if (!a_decal || !a_decal->decal || !loaded || !settings.Enabled || !IsLandscapeGeometry(a_decal->attachedGeometry.get()))
		return;
	std::scoped_lock lock(decalLock);
	if (decalGeometries.size() < 4096)
		decalGeometries[a_decal->decal.get()] = a_decal->decal;
}

RE::BSEventNotifyControl SnowDeformation::SpellCastSink::ProcessEvent(const RE::TESSpellCastEvent* a_event, RE::BSTEventSource<RE::TESSpellCastEvent>*)
{
	auto& singleton = globals::features::snowDeformation;
	if (!a_event || !a_event->object || !singleton.gatherEnabled.load(std::memory_order_relaxed))
		return RE::BSEventNotifyControl::kContinue;
	auto spell = RE::TESForm::LookupByID<RE::SpellItem>(a_event->spell);
	uint8_t element = 0;
	if (!GroundShout(spell) || !ClassifyElement(spell, element))
		return RE::BSEventNotifyControl::kContinue;
	auto ref = a_event->object.get();
	const float yaw = ref->GetAngleZ();
	const float pitch = ref->GetAngleX();
	ImpactEvent event{};
	event.kind = kImpactShout;
	event.element = element;
	event.position = ref->GetPosition() + RE::NiPoint3(std::sin(yaw) * 40.0f, std::cos(yaw) * 40.0f, 60.0f);
	event.direction = RE::NiPoint3(std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), -std::sin(pitch));
	event.source = ref->GetFormID();
	event.space = SpaceOf(ref);
	singleton.QueueImpact(event);
	return RE::BSEventNotifyControl::kContinue;
}

template <class T>
float SnowDeformation::Hooks::Actor_GetActorValue<T>::thunk(RE::ActorValueOwner* a_owner, RE::ActorValue a_value)
{
	const float value = func(a_owner, a_value);
	auto& singleton = globals::features::snowDeformation;
	if (a_value != RE::ActorValue::kSpeedMult || singleton.slowedMovers.load(std::memory_order_relaxed) == 0)
		return value;
	const auto* actor = reinterpret_cast<const RE::Actor*>(reinterpret_cast<const std::byte*>(a_owner) - singleton.actorValueOwnerOffset);
	std::scoped_lock lock(singleton.slowMutex);
	const auto found = singleton.actorSlows.find(actor->GetFormID());
	return found == singleton.actorSlows.end() ? value : value * (1.0f - found->second.cut);
}

void SnowDeformation::Hooks::Install()
{
	stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x7, BSLightingShader_RestoreGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x6, BSUtilityShader_SetupGeometry>(RE::VTABLE_BSUtilityShader[0]);
	stl::write_vfunc<0x7, BSUtilityShader_RestoreGeometry>(RE::VTABLE_BSUtilityShader[0]);
	stl::detour_thunk<Main_RenderDepth>(REL::RelocationID(100421, 107139));
	// VR's Projectile and Explosion vtables each carry one extra slot ahead of these two.
	const auto addImpactSlot = REL::Relocate(0xBD, 0xBD, 0xBE);
	const auto writeSlot = [](auto& a_func, REL::Relocation<std::uintptr_t> a_vtable, std::size_t a_slot, auto a_thunk) {
		a_func = a_vtable.write_vfunc(a_slot, a_thunk);
	};
	writeSlot(Projectile_AddImpact<RE::MissileProjectile>::func, REL::Relocation<std::uintptr_t>{ RE::VTABLE_MissileProjectile[0] }, addImpactSlot, Projectile_AddImpact<RE::MissileProjectile>::thunk);
	writeSlot(Projectile_AddImpact<RE::BeamProjectile>::func, REL::Relocation<std::uintptr_t>{ RE::VTABLE_BeamProjectile[0] }, addImpactSlot, Projectile_AddImpact<RE::BeamProjectile>::thunk);
	writeSlot(Projectile_AddImpact<RE::FlameProjectile>::func, REL::Relocation<std::uintptr_t>{ RE::VTABLE_FlameProjectile[0] }, addImpactSlot, Projectile_AddImpact<RE::FlameProjectile>::thunk);
	writeSlot(Projectile_AddImpact<RE::ConeProjectile>::func, REL::Relocation<std::uintptr_t>{ RE::VTABLE_ConeProjectile[0] }, addImpactSlot, Projectile_AddImpact<RE::ConeProjectile>::thunk);
	writeSlot(Projectile_AddImpact<RE::GrenadeProjectile>::func, REL::Relocation<std::uintptr_t>{ RE::VTABLE_GrenadeProjectile[0] }, addImpactSlot, Projectile_AddImpact<RE::GrenadeProjectile>::thunk);
	writeSlot(Explosion_Initialize::func, REL::Relocation<std::uintptr_t>{ RE::VTABLE_Explosion[0] }, REL::Relocate(0xA2, 0xA2, 0xA3), Explosion_Initialize::thunk);
	stl::write_vfunc<0x25, BSTempEffectGeometryDecal_Initialize>(RE::VTABLE_BSTempEffectGeometryDecal[0]);
	constexpr std::size_t kActorValueOwnerVtable = 5;
	constexpr std::uintptr_t kProbeAddress = 0x1000;
	globals::features::snowDeformation.actorValueOwnerOffset = static_cast<std::ptrdiff_t>(reinterpret_cast<std::uintptr_t>(reinterpret_cast<RE::Actor*>(kProbeAddress)->AsActorValueOwner()) - kProbeAddress);
	writeSlot(Actor_GetActorValue<RE::Actor>::func, REL::Relocation<std::uintptr_t>{ RE::VTABLE_Actor[kActorValueOwnerVtable] }, 1, Actor_GetActorValue<RE::Actor>::thunk);
	writeSlot(Actor_GetActorValue<RE::Character>::func, REL::Relocation<std::uintptr_t>{ RE::VTABLE_Character[kActorValueOwnerVtable] }, 1, Actor_GetActorValue<RE::Character>::thunk);
	writeSlot(Actor_GetActorValue<RE::PlayerCharacter>::func, REL::Relocation<std::uintptr_t>{ RE::VTABLE_PlayerCharacter[kActorValueOwnerVtable] }, 1, Actor_GetActorValue<RE::PlayerCharacter>::thunk);

	constexpr std::size_t kTrampolineHeadroom = 3 * 14;
	auto& singleton = globals::features::snowDeformation;
	if (SKSE::GetTrampoline().free_size() >= kTrampolineHeadroom) {
		stl::write_thunk_call<Main_Update>(Util::MainUpdateCallSite());
		singleton.gatherOnUpdate = true;
	} else {
		logger::warn("[SnowDeformation] Trampoline has {} bytes free; gathering footprints on the render thread instead", SKSE::GetTrampoline().free_size());
	}
	logger::info("[SnowDeformation] Installed hooks");
}

void SnowDeformation::PostPostLoad()
{
	Hooks::Install();
	stl::write_vfunc<0x2D, StaticCapturePass>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::write_vfunc<0x2A, StaticLightingPasses>(RE::VTABLE_BSLightingShaderProperty[0]);
	Util::PrecipitationCapture::surfaceCallback = +[] { globals::features::snowDeformation.CaptureStaticSurface(); };
	Util::PrecipitationCapture::Install();
}

void SnowDeformation::DataLoaded()
{
	if (auto source = RE::ScriptEventSourceHolder::GetSingleton()) {
		source->AddEventSink<RE::TESSpellCastEvent>(&spellCastSink);
		source->AddEventSink<RE::TESEquipEvent>(&equipSink);
		source->AddEventSink<RE::TESCellFullyLoadedEvent>(&staticCellSink);
	}
}

void SnowDeformation::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	ImGui::Checkbox(T(TKEY("include_npcs"), "Include NPCs and Creatures"), &settings.IncludeNPCs);
	ImGui::Checkbox(T(TKEY("include_objects"), "Include Dropped Items"), &settings.IncludeObjects);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("include_objects_tooltip"), "Weapons, armour, loot, arrows and other items resting on the snow press into it too, and dig themselves out of the snow blanket."));
	ImGui::Checkbox(T(TKEY("snow_drag"), "Snow Slows Rolling Items"), &settings.SnowDrag);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("snow_drag_tooltip"), "Items buried in a snow drift slow down and stop rolling sooner. Needs a snow blanket height above zero."));
	if (settings.SnowDrag)
		ImGui::SliderFloat(T(TKEY("snow_drag_strength"), "Drag Strength"), &settings.SnowDragStrength, 0.0f, kMaxDragStrength, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::Checkbox(T(TKEY("snow_slows_movers"), "Snow Slows Movement"), &settings.SnowSlowsMovers);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("snow_slows_movers_tooltip"), "The player, NPCs and creatures wading through a snow drift walk slower the deeper it is. Ghosts and cold-adapted creatures are not slowed. Needs a snow blanket height above zero."));
	if (settings.SnowSlowsMovers)
		ImGui::SliderFloat(T(TKEY("snow_slow_strength"), "Slowdown Strength"), &settings.SnowSlowStrength, 0.0f, kMaxSlowStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::Checkbox(T(TKEY("density_floor"), "Light Items Float"), &settings.DensityFloor);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("density_floor_tooltip"), "Light, broad items settle near the top of a snow drift instead of sinking to the ground."));
	ImGui::Checkbox(T(TKEY("weight_response"), "Light Items Press Less"), &settings.WeightResponse);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("weight_response_tooltip"), "Heavier items press deeper into the snow and very light ones, such as feathers, leave no print."));
	if (globals::game::isVR) {
		ImGui::Checkbox(T(TKEY("include_hands"), "Include VR Hands and Weapons"), &settings.IncludeHands);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("include_hands_tooltip"), "Your hands and the weapon or item in them press into the snow when they reach it."));
	}

	{
		Util::DisableGuard disable(!globals::features::snowCover.loaded);
		ImGui::Checkbox(T(TKEY("use_snow_cover"), "Press Into Snow Cover Snow"), &settings.UseSnowCover);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("use_snow_cover_tooltip"), "Ground that Snow Cover paints white takes prints too, not only vanilla snow textures."));

	ImGui::Checkbox(T(TKEY("soft_ground"), "Soft Landscape Materials"), &settings.SoftGround);
	if (settings.SoftGround && ImGui::TreeNode(T(TKEY("surface_profiles"), "Landscape Surface Profiles"))) {
		constexpr const char* names[] = { "Snow", "Mud", "Sand", "Ash", "Dirt", "Grass", "Gravel", "Stone" };
		for (size_t i = 1; i < 7; ++i) {
			ImGui::PushID(static_cast<int>(i));
			ImGui::Checkbox(names[i], &settings.SurfaceEnabled[i]);
			if (settings.SurfaceEnabled[i] && ImGui::TreeNode(T(TKEY("response"), "Response"))) {
				ImGui::SliderFloat(T(TKEY("surface_depth"), "Depth multiplier"), &settings.SurfaceDepth[i], 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SliderFloat(T(TKEY("surface_radius"), "Radius multiplier"), &settings.SurfaceRadius[i], 0.25f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SliderFloat(T(TKEY("surface_rim"), "Rim multiplier"), &settings.SurfaceRim[i], 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SliderFloat(T(TKEY("surface_lifetime"), "Lifetime multiplier"), &settings.SurfaceLifetime[i], 0.1f, 5.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
				ImGui::TreePop();
			}
			ImGui::PopID();
		}
		ImGui::TreePop();
	}

	ImGui::Checkbox(T(TKEY("displace_shadows"), "Displace Shadows"), &settings.DisplaceShadows);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("displace_shadows_tooltip"), "Also press prints into the sun shadow map, so prints are not shadowed by the flat snow surface above them."));

	{
		Util::DisableGuard blanketDisable(settings.BlanketHeight > 0.0f);
		ImGui::Checkbox(T(TKEY("sink_actors"), "Sink Into Prints"), &settings.SinkActors);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("sink_actors_tooltip"), "Without a snow blanket, lowers characters standing in prints by the print depth so they do not float above them."));

	ImGui::SliderFloat(T(TKEY("blanket_height"), "Snow Blanket Height"), &settings.BlanketHeight, 0.0f, kMaxBlanketHeight, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("blanket_height_tooltip"), "Raises snowy ground by this many units so footprints become trenches down to the real ground. Ground under roofs and trees stays low. 0 turns it off."));
	ImGui::SliderFloat(T(TKEY("depth"), "Print Depth"), &settings.Depth, 1.0f, 20.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("depth_tooltip"), "How deep a foot presses into the snow, in game units."));
	ImGui::SliderFloat(T(TKEY("lifetime"), "Lifetime"), &settings.Lifetime, 10.0f, 1800.0f, "%.0f s", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("lifetime_tooltip"), "Seconds until a print has filled back in to a tenth of its depth. Prints fill faster while it is snowing."));
	ImGui::SliderFloat(T(TKEY("triangle_size"), "Triangle Size"), &settings.TrianglePixels, 2.0f, 32.0f, "%.0f px", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("triangle_size_tooltip"), "On-screen size of the triangles generated over prints, in pixels. Lower is sharper and costs more."));
}

void SnowDeformation::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	ImGui::Text("%s: %u", T(TKEY("debug_stamps"), "Stamps last frame"), debugShown.stamps);
	ImGui::Text("%s: %u / %u", T(TKEY("debug_tiles"), "Active / updated tiles"), debugShown.activeTiles, debugShown.dispatchedTiles);
	ImGui::Text("%s: %u / %u / %u / %u", T(TKEY("debug_draws"), "Displaced draws (depth / lighting / shadow / decal)"), debugShown.depthDraws, debugShown.lightingDraws, debugShown.shadowDraws, debugShown.decalDraws);
	ImGui::Text("%s: %u / %u", T(TKEY("debug_rejects"), "Draws skipped (layout / camera)"), debugShown.layoutRejects, debugShown.skippedDraws);
	ImGui::Text("%s: %s", T(TKEY("debug_snow_cover"), "Snow Cover gating"), debugShown.snowCover ? T("common.yes", "Yes") : T("common.no", "No"));
	ImGui::Text("%s: %s", T(TKEY("debug_layout"), "Landscape shader layout"),
		lightingLayoutSeen ? T(TKEY("debug_layout_valid"), "Valid") : T(TKEY("debug_layout_unknown"), "Not seen yet"));
	ImGui::Text("%s: %zu", T(TKEY("debug_blocked"), "Landscape pieces recently blocked after a mismatch"), lightingRejected.size());
	ImGui::Text("%s: %u (%.1f)", T(TKEY("debug_sunk"), "Actors sunk into prints (deepest)"), sunkActors, deepestSink);
	ImGui::Text("%s: %s (%u / %d)", T(TKEY("debug_blanket"), "Snow blanket (land texels ready)"), blanketActive ? T("common.yes", "Yes") : T("common.no", "No"), blanketReady,
		kBlanketTexels * kBlanketTexels);
	ImGui::Text("Static snow: %s (%s)", staticFailed ? "Unavailable" : (staticReady ? "Ready" : "Waiting"), staticFieldStatus);
	ImGui::Text("Capture callbacks/attempts/completed: %u / %u / %u", staticCaptureCallbacks, staticCaptureAttempts, staticCaptureCompleted);
	ImGui::Text("Capture passes visited/submitted/eligible: %u / %u / %u", staticCaptureVisited.load(std::memory_order_relaxed), staticCaptureSubmitted.load(std::memory_order_relaxed), staticCaptureEligible.load(std::memory_order_relaxed));
	ImGui::Text("Capture mode: %s", staticClassifiedDisabled ? "Three-pass fallback" : "Classified candidate");
	ImGui::Text("Static draws (eligible/depth/lighting): %u / %u / %u", debugShown.staticEligibleDraws, debugShown.staticDepthDraws, debugShown.staticLightingDraws);
	ImGui::Text("Static preflight (no plan/variant/descriptor): %u / %u / %u", debugShown.staticNoPlan, debugShown.staticVariantRejects, debugShown.staticDescriptorRejects);
	ImGui::Text("Lighting plans collected: %u", staticPlansCollected.load(std::memory_order_relaxed));
	ImGui::Text("Actor shape diagnostics (cumulative): projected %u, wade %u, static-only %u", actorProjectedContacts.load(std::memory_order_relaxed), actorWadeContacts.load(std::memory_order_relaxed), actorStaticCandidates.load(std::memory_order_relaxed));
	ImGui::Text("Actor unavailable: unsupported shapes %u, no shapes %u, no root land %u", actorUnsupportedShapes.load(std::memory_order_relaxed), actorNoShapes.load(std::memory_order_relaxed), actorNoRootLand.load(std::memory_order_relaxed));
	if (staticRaiseValid) ImGui::Text("Static coverage age: %llu frames", static_cast<unsigned long long>(frameIndex-staticRaiseFrame));
	if (staticReady) {
		BUFFER_VIEWER_NODE_TITLE(staticCaptures[staticCaptureIndex].depth[0], "Static zenith depth", 0.25f)
		BUFFER_VIEWER_NODE_TITLE(staticRawRaise, "Static blanket raise before coverage-edge taper", 0.25f)
		BUFFER_VIEWER_NODE_TITLE(staticRaise, "Static blanket raise", 0.25f)
		BUFFER_VIEWER_NODE_TITLE(staticPlane, "Static surface plane", 0.25f)
	}
	if (ImGui::Button(T(TKEY("clear_prints"), "Clear Prints")))
		ClearField();
}

void SnowDeformation::RegisterUxActions()
{
	FEATURE_COMMAND("ClearPrints", "Clear every footprint and trail from the Snow Deformation field.", [](Feature* self, const json&) {
		static_cast<SnowDeformation*>(self)->commandClearField.store(true, std::memory_order_relaxed);
	});
}

json SnowDeformation::GetDiagnostics()
{
	json objects = json::array();
	{
		std::scoped_lock lock(stampLock);
		for (const auto& sample : objectSamples)
			objects.push_back({ { "Name", sample.name }, { "Weight", sample.weight }, { "Radius", sample.radius }, { "Area", sample.area }, { "Pressure", sample.pressure }, { "Scale", sample.scale }, { "Clearance", sample.clearance }, { "Physics", sample.physics }, { "Depression", sample.depression }, { "Impact", sample.impact } });
	}
	return {
		{ "Objects", objects },
		{ "PhysicsBodies", physicsBodies.load(std::memory_order_relaxed) },
		{ "SlowedMovers", slowedMovers.load(std::memory_order_relaxed) },
		{ "PlayerSlowCut", playerSlowCut.load(std::memory_order_relaxed) },
		{ "PlayerBuried", playerBuried.load(std::memory_order_relaxed) },
		{ "Active", IsActiveContext() },
		{ "Stamps", debugShown.stamps },
		{ "HandStamps", handStamps.load(std::memory_order_relaxed) },
		{ "HandCapsules", handCapsules.load(std::memory_order_relaxed) },
		{ "HandNodes", handNodes.load(std::memory_order_relaxed) },
		{ "HandNoLand", handNoLand.load(std::memory_order_relaxed) },
		{ "HandOutOfReach", handOutOfReach.load(std::memory_order_relaxed) },
		{ "HandResting", handResting.load(std::memory_order_relaxed) },
		{ "HandProbe", { handProbeZ.load(std::memory_order_relaxed), handProbeLandZ.load(std::memory_order_relaxed), handProbeRadius.load(std::memory_order_relaxed) } },
		{ "ActiveTiles", debugShown.activeTiles },
		{ "DispatchedTiles", debugShown.dispatchedTiles },
		{ "DepthDraws", debugShown.depthDraws },
		{ "LightingDraws", debugShown.lightingDraws },
		{ "ShadowDraws", debugShown.shadowDraws },
		{ "DecalDraws", debugShown.decalDraws },
		{ "SkippedDraws", debugShown.skippedDraws },
		{ "LayoutRejects", debugShown.layoutRejects },
		{ "SnowCoverGating", debugShown.snowCover },
		{ "Snowfall", debugShown.snowfall },
		{ "LandscapeLayoutSeen", lightingLayoutSeen },
		{ "BlanketActive", blanketActive },
		{ "StaticReady", staticReady },
		{ "StaticFailed", staticFailed },
		{ "StaticFieldStatus", staticFieldStatus },
		{ "StaticCaptureCallbacks", staticCaptureCallbacks },
		{ "StaticCaptureAttempts", staticCaptureAttempts },
		{ "StaticCaptureCompleted", staticCaptureCompleted },
		{ "StaticCaptureVisited", staticCaptureVisited.load(std::memory_order_relaxed) },
		{ "StaticCaptureSubmitted", staticCaptureSubmitted.load(std::memory_order_relaxed) },
		{ "StaticCaptureEligible", staticCaptureEligible.load(std::memory_order_relaxed) },
		{ "StaticPlansCollected", staticPlansCollected.load(std::memory_order_relaxed) },
		{ "StaticEligibleDraws", debugShown.staticEligibleDraws },
		{ "StaticDepthDraws", debugShown.staticDepthDraws },
		{ "StaticLightingDraws", debugShown.staticLightingDraws },
		{ "StaticNoPlan", debugShown.staticNoPlan },
		{ "StaticVariantRejects", debugShown.staticVariantRejects },
		{ "StaticDescriptorRejects", debugShown.staticDescriptorRejects },
		{ "ActorProjectedContacts", actorProjectedContacts.load(std::memory_order_relaxed) },
		{ "ActorWadeContacts", actorWadeContacts.load(std::memory_order_relaxed) },
		{ "ActorStaticCandidates", actorStaticCandidates.load(std::memory_order_relaxed) },
		{ "ActorUnsupportedShapes", actorUnsupportedShapes.load(std::memory_order_relaxed) },
		{ "ActorNoShapes", actorNoShapes.load(std::memory_order_relaxed) },
		{ "ActorNoRootLand", actorNoRootLand.load(std::memory_order_relaxed) },
		{ "BlanketReadyTexels", blanketReady },
		{ "SunkActors", sunkActors },
		{ "DeepestSink", deepestSink }
	};
}

void SnowDeformation::LoadSettings(json& o_json)
{
	settings = o_json;
	const Settings defaults{};
	auto sanitize = [](float& a_value, float a_default, float a_min, float a_max) {
		a_value = std::clamp(std::isfinite(a_value) ? a_value : a_default, a_min, a_max);
	};
	sanitize(settings.BlanketHeight, defaults.BlanketHeight, 0.0f, kMaxBlanketHeight);
	sanitize(settings.Depth, defaults.Depth, 1.0f, 20.0f);
	sanitize(settings.SnowDragStrength, defaults.SnowDragStrength, 0.0f, kMaxDragStrength);
	sanitize(settings.SnowSlowStrength, defaults.SnowSlowStrength, 0.0f, kMaxSlowStrength);
	sanitize(settings.Lifetime, defaults.Lifetime, 10.0f, 1800.0f);
	sanitize(settings.TrianglePixels, defaults.TrianglePixels, 2.0f, 32.0f);
	for (size_t i = 1; i < settings.SurfaceDepth.size(); ++i) {
		sanitize(settings.SurfaceDepth[i], defaults.SurfaceDepth[i], 0.0f, 3.0f);
		sanitize(settings.SurfaceRadius[i], defaults.SurfaceRadius[i], 0.25f, 2.0f);
		sanitize(settings.SurfaceRim[i], defaults.SurfaceRim[i], 0.0f, 3.0f);
		sanitize(settings.SurfaceLifetime[i], defaults.SurfaceLifetime[i], 0.1f, 5.0f);
	}
	settings.SurfaceEnabled[7] = false;
}

void SnowDeformation::SaveSettings(json& o_json)
{
	o_json = settings;
}

void SnowDeformation::RestoreDefaultSettings()
{
	settings = {};
}

#undef I18N_KEY_PREFIX

namespace
{
	constexpr uint32_t kStaticFieldSize = 1024;
	constexpr float kStaticFieldCell = 2.0f;
	constexpr uint32_t kStaticTileSize = 32;
	constexpr uint32_t kStaticTileCount = kStaticFieldSize / kStaticTileSize;
	static_assert(kStaticTileCount == 32 && kStaticFieldSize == 1024);
	constexpr float kStaticCaptureExtent = 4096.0f;
	constexpr uint64_t kStaticCaptureInterval = 600;
	// Keep the capture within the existing 512-unit validity margin.
	constexpr float kStaticCaptureMove = 256.0f;
	constexpr uint64_t kStaticCoverageInterval = 4;
	constexpr float kStaticCoverageMove = 8.0f;
	constexpr uint32_t kStaticSummaryTile = 16;
	constexpr float kStaticResidual = 2.0f;
	constexpr float kStaticMatch = 1.5f;

	struct alignas(16) StaticParams
	{
		REX::W32::XMFLOAT4X4 inverse, projection;
		PackedFloat4 eye, player, origin, snapshot, drawOffset, tuning;
		REX::W32::XMFLOAT4X4 previousInverse, previousProjection;
		PackedFloat4 previousEye;
	};
	struct alignas(16) StaticStampParams
	{
		PackedFloat4 control;
		PackedFloat4 metadata[SnowDeformation::kMaxCandidates];
		PackedFloat4 points[SnowDeformation::kMaxCandidates];
		PackedFloat4 shapes[SnowDeformation::kMaxCandidates];
		PackedFloat4 rims[SnowDeformation::kMaxCandidates];
		PackedFloat4 capsuleA[SnowDeformation::kMaxCandidates];
		PackedFloat4 capsuleB[SnowDeformation::kMaxCandidates];
		PackedFloat4 motion[SnowDeformation::kMaxCandidates];
		PackedFloat4 previousA[SnowDeformation::kMaxCandidates], previousB[SnowDeformation::kMaxCandidates];
	};
	static_assert(sizeof(StaticParams) == 368);
	static_assert(sizeof(StaticStampParams) == (1 + 9 * SnowDeformation::kMaxCandidates) * 16);
	static_assert(sizeof(StaticStampParams) <= 65536);

	std::unique_ptr<Texture2D> MakeStaticTexture(uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_format, const char* a_name)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = a_width;
		desc.Height = a_height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		auto result = std::make_unique<Texture2D>(desc, a_name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = a_format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srv.Texture2D.MipLevels = 1;
		result->CreateSRV(srv);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = a_format;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		result->CreateUAV(uav);
		return result;
	}

	bool StaticGeometry(RE::BSGeometry* a_geometry)
	{
		if (!a_geometry || !a_geometry->AsTriShape() || a_geometry->GetGeometryRuntimeData().skinInstance || a_geometry->HasAnimation())
			return false;
		auto* ref = a_geometry->GetUserData();
		auto* base = ref ? ref->GetBaseObject() : nullptr;
		return base && base->GetFormType() == RE::FormType::Static && !ref->IsActor() && !ref->CanBeMoved() && !base->IsBoundAnimObject();
	}
}

bool SnowDeformation::StaticEligible(RE::BSGeometry* a_geometry) const
{
	if (!StaticGeometry(a_geometry))
		return false;
	const auto& cover = globals::features::snowCover;
	const char* name = a_geometry->name.c_str();
	if (cover.blacklist.contains(name ? std::string_view(name) : std::string_view{}))
		return false;
	auto* property = a_geometry->GetGeometryRuntimeData().shaderProperty.get();
	if (!property)
		return false;
	using F = RE::BSShaderProperty::EShaderPropertyFlag;
	const auto alpha = static_cast<RE::NiAlphaProperty*>(a_geometry->GetGeometryRuntimeData().alphaProperty.get());
	return property->flags.any(F::kZBufferWrite) && property->flags.none(F::kTreeAnim, F::kSkinned, F::kRefraction, F::kTempRefraction, F::kEyeReflect, F::kDecal, F::kDynamicDecal, F::kLODLandscape, F::kLODObjects, F::kHDLODObjects) && (!alpha || (!alpha->GetAlphaBlending() && !alpha->GetAlphaTesting()));
}

RE::BSShaderProperty::RenderPassArray* SnowDeformation::StaticCapturePass::thunk(RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, uint32_t a_mode, RE::BSGraphics::BSShaderAccumulator* a_accumulator)
{
	if (Util::PrecipitationCapture::currentPurpose != Util::PrecipitationCapture::Purpose::SnowSurface)
		return func(a_property, a_geometry, a_mode, a_accumulator);
	auto& self = globals::features::snowDeformation;
	auto* passes = &a_property->occlusionPasses;
	passes->Clear();
	using F = RE::BSShaderProperty::EShaderPropertyFlag;
	using U = RE::BSUtilityShader::Flags;
	const bool terrain = IsLandscapeGeometry(a_geometry);
	self.staticCaptureVisited.fetch_add(1, std::memory_order_relaxed);
	if (!a_property->flags.any(F::kZBufferWrite) || a_property->flags.any(F::kSkinned, F::kTreeAnim, F::kLODLandscape, F::kLODObjects, F::kHDLODObjects, F::kRefraction, F::kTempRefraction, F::kDecal, F::kDynamicDecal) || (!terrain && !StaticGeometry(a_geometry)))
		return passes;
	const uint32_t mode = self.staticCaptureMode.load(std::memory_order_acquire);
	if ((mode == 1 && !self.StaticEligible(a_geometry)) || (mode == 2 && !terrain))
		return passes;
	const auto alpha = static_cast<RE::NiAlphaProperty*>(a_geometry->GetGeometryRuntimeData().alphaProperty.get());
	if (alpha && alpha->GetAlphaBlending() && !alpha->GetAlphaTesting())
		return passes;
	auto batch = a_accumulator->GetRuntimeData().batchRenderer;
	batch->geometryGroups[14]->flags &= ~1;
	stl::enumeration<U> technique;
	technique.set(U::RenderDepth);
	if (a_property->flags.any(F::kVertexColors)) technique.set(U::Vc);
	if (alpha && alpha->GetAlphaTesting()) { technique.set(U::Texture); technique.set(U::AlphaTest); }
	constexpr uint32_t utilityGeneralStart = 0x2B;
	passes->EmplacePass(globals::game::utilityShader, a_property, a_geometry, technique.underlying() + utilityGeneralStart);
	self.staticCaptureSubmitted.fetch_add(1, std::memory_order_relaxed);
	if (!terrain && self.StaticEligible(a_geometry))
		self.staticCaptureEligible.fetch_add(1, std::memory_order_relaxed);
	return passes;
}

void SnowDeformation::RestoreClassifiedCaptureDraw()
{
	auto& saved=staticClassifiedState;
	if (!saved.bound) return;
	auto* context=globals::d3d::context;
	context->OMSetRenderTargets(static_cast<UINT>(saved.targets.size()),saved.targets.data(),saved.depth.get());
	context->OMSetBlendState(saved.blend.get(),saved.blendFactor,saved.sampleMask);
	context->VSSetShader(saved.vs.get(),nullptr,0);
	context->PSSetShader(saved.ps.get(),nullptr,0);
	auto* previous=saved.constants.get();
	context->PSSetConstantBuffers(9,1,&previous);
	for (auto*& target:saved.targets) { if (target) target->Release(); target=nullptr; }
	saved.depth=nullptr; saved.vs=nullptr; saved.ps=nullptr; saved.blend=nullptr; saved.constants=nullptr;
	saved.bound=false;
}

void SnowDeformation::ApplyClassifiedCaptureDraw()
{
	RestoreClassifiedCaptureDraw();
	if (staticClassifiedFailed) return;
	auto* pass=staticCaptureDrawPass;
	auto* state=globals::state;
	auto& capture=staticCaptures[1-staticCaptureIndex];
	if (!pass || !pass->geometry || !pass->shaderProperty || !state->currentShader || state->currentShader->shaderType.get()!=RE::BSShader::Type::Utility || !capture.classification || !capture.depth[0]) {
		staticClassifiedFailed=true;
		return;
	}
	using F=RE::BSShaderProperty::EShaderPropertyFlag;
	const bool vertexColor=pass->shaderProperty->flags.any(F::kVertexColors);
	const auto* alpha=static_cast<RE::NiAlphaProperty*>(pass->geometry->GetGeometryRuntimeData().alphaProperty.get());
	const bool alphaTest=alpha && alpha->GetAlphaTesting();
	const uint32_t variant=(vertexColor?1u:0u)|(alphaTest?2u:0u);
	auto& shaders=staticClassifiedShaders[variant];
	if (!shaders.vs || !shaders.ps) {
		std::vector<std::pair<const char*,const char*>> defines{{"SD_STATIC_CAPTURE","1"},{"RENDER_DEPTH","1"}};
		if (vertexColor) defines.push_back({"VC","1"});
		if (alphaTest) { defines.push_back({"ALPHA_TEST","1"}); defines.push_back({"TEXTURE","1"}); }
		shaders.vs.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\Utility.hlsl",defines,"vs_5_0")));
		shaders.ps.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Utility.hlsl",defines,"ps_5_0")));
		if (!shaders.vs || !shaders.ps) { staticClassifiedFailed=true; return; }
	}
	auto* context=globals::d3d::context;
	D3D11_VIEWPORT viewport{}; UINT viewportCount=1;
	context->RSGetViewports(&viewportCount,&viewport);
	winrt::com_ptr<ID3D11DepthStencilView> depth;
	context->OMGetRenderTargets(0,nullptr,depth.put());
	if (depth.get()!=capture.depth[0]->dsv.get() || viewportCount!=1 || viewport.TopLeftX!=0 || viewport.TopLeftY!=0 || viewport.Width!=static_cast<float>(capture.depth[0]->desc.Width) || viewport.Height!=static_cast<float>(capture.depth[0]->desc.Height)) {
		staticClassifiedFailed=true;
		return;
	}
	const bool terrain=IsLandscapeGeometry(pass->geometry);
	const bool eligible=!terrain && StaticEligible(pass->geometry);
	const bool rooftop=eligible && globals::features::snowCover.IsBuilding(pass->geometry->GetUserData());
	if (!staticClassifiedConstants) staticClassifiedConstants=std::make_unique<ConstantBuffer>(ConstantBufferDesc<PackedFloat4>(),"SnowDeformation::CaptureClass");
	staticClassifiedConstants->Update(PackedFloat4{terrain?1.0f:(eligible?2.0f:3.0f),rooftop?1.0f:0.0f,0,0});
	auto& saved=staticClassifiedState;
	context->OMGetRenderTargets(static_cast<UINT>(saved.targets.size()),saved.targets.data(),saved.depth.put());
	context->OMGetBlendState(saved.blend.put(),saved.blendFactor,&saved.sampleMask);
	context->VSGetShader(saved.vs.put(),nullptr,nullptr);
	context->PSGetShader(saved.ps.put(),nullptr,nullptr);
	context->PSGetConstantBuffers(9,1,saved.constants.put());
	saved.bound=true;
	auto* target=capture.classification->rtv.get();
	context->OMSetRenderTargets(1,&target,saved.depth.get());
	context->OMSetBlendState(nullptr,nullptr,~0u);
	context->VSSetShader(shaders.vs.get(),nullptr,0);
	context->PSSetShader(shaders.ps.get(),nullptr,0);
	auto* constants=staticClassifiedConstants->CB();
	context->PSSetConstantBuffers(9,1,&constants);
	++staticClassifiedDraws;
}

void SnowDeformation::ResetStaticField()
{
	staticReady = false;
	staticSelectionValid = false;
	staticCapturePending = false;
	staticGatherReady.store(false, std::memory_order_relaxed);
	staticFieldValid = false;
	staticHistoryValid = false;
	staticRaiseValid = false;
	staticHistorySameRaise = false;
	staticSnapshotFrame = 0;
	staticCaptureFrame = 0;
	staticCaptureDirty.store(true, std::memory_order_release);
	for (auto& capture : staticCaptures) capture.ready = false;
	staticPrepassRouted.clear();
	staticLightingSeen.clear();
	staticFrameRoutes.clear();
	staticFrameVariants.clear();
	{ std::scoped_lock lock(staticPassLock); staticPassPlans.clear(); }
}

RE::BSEventNotifyControl SnowDeformation::StaticCellSink::ProcessEvent(const RE::TESCellFullyLoadedEvent*, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*)
{
	globals::features::snowDeformation.staticCaptureDirty.store(true, std::memory_order_release);
	return RE::BSEventNotifyControl::kContinue;
}

void SnowDeformation::CaptureStaticSurface()
{
	++staticCaptureCallbacks;
	if (Util::PrecipitationCapture::currentPurpose != Util::PrecipitationCapture::Purpose::None || staticFailed || staticCapturePending || !IsActiveContext() || !IsSnowCoverActive() || settings.BlanketHeight <= 0.0f || globals::state->isMapMenuOpen || globals::game::isVR)
		return;
	auto* sky = globals::game::sky;
	auto* renderer = globals::game::renderer;
	auto* player = globals::game::player;
	if (!sky || !sky->precip || !renderer || !player || !player->GetWorldspace()) return;
	const auto position = player->GetPosition();
	const auto world = player->GetWorldspace()->GetFormID();
	const auto& active = staticCaptures[staticCaptureIndex];
	if (!staticCaptureDirty.load(std::memory_order_acquire) && active.ready && active.worldspace == world && std::max(std::abs(active.centre.x-position.x), std::abs(active.centre.y-position.y)) < kStaticCaptureMove && globals::state->frameCount - staticCaptureFrame < kStaticCaptureInterval)
		return;
	staticCaptureDirty.exchange(false, std::memory_order_acq_rel);
	++staticCaptureAttempts;
	const SKSE::stl::scope_exit resetMode([this]() noexcept { staticCaptureMode.store(0, std::memory_order_release); });
	CS_GPU_PASS("SnowDeformation::StaticCapture");
	auto& next = staticCaptures[1-staticCaptureIndex];
	next.ready = false;
	auto& target = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP];
	if (!target.texture || !target.depthSRV || !target.views[0]) return;
	try {
		D3D11_TEXTURE2D_DESC desc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
		target.texture->GetDesc(Util::AsW32(&desc));
		target.depthSRV->GetDesc(Util::AsW32(&srv));
		target.views[0]->GetDesc(Util::AsW32(&dsv));
		if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.Width == 0 || desc.Height == 0) return;
		constexpr const char* names[] = { "SnowDeformation::StaticAllDepth", "SnowDeformation::StaticEligibleDepth", "SnowDeformation::StaticLandDepth" };
		const auto ensureDepth = [&](size_t i) {
			if (!next.depth[i] || next.depth[i]->desc.Width != desc.Width || next.depth[i]->desc.Height != desc.Height || next.depth[i]->desc.Format != desc.Format) {
				auto texture = std::make_unique<Texture2D>(desc,names[i]);
				texture->CreateSRV(srv);
				texture->CreateDSV(dsv);
				next.depth[i] = std::move(texture);
			}
		};
		ensureDepth(0);
		static float& cube = RE::Precipitation::GetCubeSize();
		static auto& direction = *reinterpret_cast<RE::NiPoint3*>(REL::RelocationID(515509,401648).address());
		Util::FullscreenPassScope gpuState(globals::d3d::context);
		Util::PrecipitationCapture::Scope scope(*sky->precip,target,cube,direction,Util::PrecipitationCapture::Purpose::SnowSurface);
		scope.SetDirection({0,0,-1});
		const SKSE::stl::scope_exit restoreDraw([this]() noexcept {
			RestoreClassifiedCaptureDraw();
			staticCaptureDrawPass = nullptr;
			globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET, RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND, RE::BSGraphics::ShaderFlags::DIRTY_VIEWPORT);
		});
		next.classified=false;
		if (!staticClassifiedDisabled) {
			try {
				if (!next.classification || next.classification->desc.Width != desc.Width || next.classification->desc.Height != desc.Height) {
					D3D11_TEXTURE2D_DESC color{};
					color.Width=desc.Width; color.Height=desc.Height; color.MipLevels=1; color.ArraySize=1;
					color.Format=DXGI_FORMAT_R32G32B32A32_FLOAT; color.SampleDesc.Count=1;
					color.BindFlags=D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
					auto texture=std::make_unique<Texture2D>(color,"SnowDeformation::ClassifiedCapture");
					D3D11_RENDER_TARGET_VIEW_DESC rtv{}; rtv.Format=color.Format; rtv.ViewDimension=D3D11_RTV_DIMENSION_TEXTURE2D;
					D3D11_SHADER_RESOURCE_VIEW_DESC colorSrv{}; colorSrv.Format=color.Format; colorSrv.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2D; colorSrv.Texture2D.MipLevels=1;
					texture->CreateRTV(rtv); texture->CreateSRV(colorSrv);
					next.classification=std::move(texture);
				}
				staticClassifiedFailed=false;
				staticClassifiedDraws=0;
				staticCaptureMode.store(3,std::memory_order_release);
				const float clear[4]={};
				globals::d3d::context->ClearRenderTargetView(next.classification->rtv.get(),clear);
				scope.Bind(*next.depth[0],kStaticCaptureExtent);
				scope.SetupProjection();
				next.projection=scope.RenderMask();
				RestoreClassifiedCaptureDraw();
				staticCaptureDrawPass=nullptr;
				next.classified=!staticClassifiedFailed && staticClassifiedDraws!=0;
			} catch (const std::exception& e) {
				RestoreClassifiedCaptureDraw();
				staticCaptureDrawPass=nullptr;
				logger::warn("[SnowDeformation] Classified capture failed: {}",e.what());
			}
			if (!next.classified) {
				staticClassifiedDisabled=true;
				logger::warn("[SnowDeformation] Classified capture unsupported; using three depth passes");
			}
		}
		if (next.classified) {
			next.depth[1].reset();
			next.depth[2].reset();
		} else {
			next.classification.reset();
		}
		for (uint32_t mode=0; !next.classified && mode<next.depth.size(); ++mode) {
			ensureDepth(mode);
			staticCaptureMode.store(mode, std::memory_order_release);
			scope.Bind(*next.depth[mode],kStaticCaptureExtent);
			scope.SetupProjection();
			const auto projection = scope.RenderMask();
			if (mode==0) next.projection=projection;
			else if (std::memcmp(&projection, &next.projection, sizeof(projection)) != 0) {
				staticCaptureFrame = globals::state->frameCount;
				logger::warn("[SnowDeformation] Static capture projections differ; discarding incomplete replacement");
				return;
			}
		}
		next.centre=position;
		next.worldspace=world;
		staticCapturePending=true;
		++staticCaptureCompleted;
		staticCaptureFrame=globals::state->frameCount;
	} catch (const std::exception& e) {
		staticFailed=true;
		ResetStaticField();
		logger::error("[SnowDeformation] Static capture unavailable: {}",e.what());
	}
}

void SnowDeformation::UpdateStaticField(const RE::NiPoint3& a_position, float a_decay, bool a_cover, bool a_skylighting)
{
	staticReady=false;
	staticSelectionValid=false;
	staticHistoryValid=false;
	staticGatherReady.store(false,std::memory_order_relaxed);
	if (!IsSnowCoverActive() || settings.BlanketHeight <= 0 || globals::game::isVR) {
		staticFieldStatus = "Snow Cover/blanket unavailable or VR";
		ResetStaticField();
		return;
	}
	if (staticFailed || !a_cover) {
		staticFieldStatus = staticFailed ? "Static shader/resource failure" : "No Snow Cover snapshot";
		return;
	}
	if (staticValidationPending && staticCaptureReadback) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		auto* context=globals::d3d::context;
		const HRESULT result=context->Map(staticCaptureReadback.get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&mapped);
		if (SUCCEEDED(result)) {
			const bool invalid=*static_cast<const uint32_t*>(mapped.pData)!=0;
			context->Unmap(staticCaptureReadback.get(),0);
			staticValidationPending=false;
			if (invalid) {
				staticClassifiedDisabled=true;
				staticCaptureDirty.store(true,std::memory_order_release);
				logger::warn("[SnowDeformation] Classified capture did not match winning depth; reverting to three depth passes");
			}
		}
	}
	const uint32_t oldCaptureIndex=staticCaptureIndex;
	bool changed=false;
	if (staticCapturePending && staticCaptures[1-staticCaptureIndex].ready) {
		staticCaptureIndex=1-staticCaptureIndex;
		staticCapturePending=false;
		changed=true;
	}
	auto& capture=staticCaptures[staticCaptureIndex];
	if (!capture.ready || capture.worldspace!=windowWorldspace || !capture.depth[0] || std::max(std::abs(capture.centre.x-a_position.x),std::abs(capture.centre.y-a_position.y))>512.0f) {
		staticFieldStatus = !capture.ready ? (staticCapturePending ? "Waiting for capture publication" : "No completed capture") : "Capture outside valid window";
		return;
	}
	staticFieldStatus = "Updating static field";
	try {
		const auto width=capture.depth[0]->desc.Width, height=capture.depth[0]->desc.Height;
		const bool consecutive = staticFieldValid && staticSnapshotFrame + 1 == frameIndex;
		staticHistoryChangedCapture = false;
		if (changed && consecutive && staticClass && staticPlane) {
			const auto& old = staticCaptures[oldCaptureIndex];
			if (old.ready && old.worldspace == capture.worldspace && old.depth[0] && old.depth[0]->desc.Width == width && old.depth[0]->desc.Height == height && old.depth[0]->desc.Format == capture.depth[0]->desc.Format && staticClass->desc.Width == width && staticClass->desc.Height == height) {
				if (!staticHistoryDepth || staticHistoryDepth->desc.Width != width || staticHistoryDepth->desc.Height != height || staticHistoryDepth->desc.Format != old.depth[0]->desc.Format) {
					D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
					old.depth[0]->srv->GetDesc(&srv);
					staticHistoryDepth=std::make_unique<Texture2D>(old.depth[0]->desc,"SnowDeformation::StaticHistoryDepth");
					staticHistoryDepth->CreateSRV(srv);
					staticHistoryClass=MakeStaticTexture(width,height,DXGI_FORMAT_R32_UINT,"SnowDeformation::StaticHistoryClass");
					staticHistoryPlane=MakeStaticTexture(width,height,DXGI_FORMAT_R16G16B16A16_FLOAT,"SnowDeformation::StaticHistoryPlane");
				}
				auto* historyContext=globals::d3d::context;
				historyContext->CopyResource(staticHistoryDepth->resource.get(),old.depth[0]->resource.get());
				historyContext->CopyResource(staticHistoryClass->resource.get(),staticClass->resource.get());
				historyContext->CopyResource(staticHistoryPlane->resource.get(),staticPlane->resource.get());
				staticHistoryProjection=old.projection;
				staticHistoryEye=old.eye;
				staticHistoryChangedCapture=true;
			}
		}
		if (!staticClass || staticClass->desc.Width!=width || staticClass->desc.Height!=height) {
			staticClass=MakeStaticTexture(width,height,DXGI_FORMAT_R32_UINT,"SnowDeformation::StaticClass");
			staticPlane=MakeStaticTexture(width,height,DXGI_FORMAT_R16G16B16A16_FLOAT,"SnowDeformation::StaticPlane");
			staticPlaneScratch=MakeStaticTexture(width,height,DXGI_FORMAT_R16G16B16A16_FLOAT,"SnowDeformation::StaticPlaneScratch");
			staticRawRaise=MakeStaticTexture(width,height,DXGI_FORMAT_R32_FLOAT,"SnowDeformation::StaticRawRaise");
			staticPreviousRaw=MakeStaticTexture(width,height,DXGI_FORMAT_R32_FLOAT,"SnowDeformation::StaticPreviousRaw");
			staticRaise=MakeStaticTexture(width,height,DXGI_FORMAT_R32_FLOAT,"SnowDeformation::StaticRaise");
			staticPreviousRaise=MakeStaticTexture(width,height,DXGI_FORMAT_R32_FLOAT,"SnowDeformation::StaticPreviousRaise");
			staticLinks=MakeStaticTexture(width,height,DXGI_FORMAT_R32_UINT,"SnowDeformation::StaticLinks");
			staticSummary=MakeStaticTexture((width+kStaticSummaryTile-1)/kStaticSummaryTile,(height+kStaticSummaryTile-1)/kStaticSummaryTile,DXGI_FORMAT_R32G32B32A32_FLOAT,"SnowDeformation::StaticSummary");
			staticRaiseValid=false;
			changed=true;
		}
		if (!staticField[0] || !staticField[1] || !staticTileActivity[0] || !staticTileActivity[1]) {
			staticField[0]=MakeStaticTexture(kStaticFieldSize,kStaticFieldSize,DXGI_FORMAT_R32G32_FLOAT,"SnowDeformation::StaticFieldA");
			staticField[1]=MakeStaticTexture(kStaticFieldSize,kStaticFieldSize,DXGI_FORMAT_R32G32_FLOAT,"SnowDeformation::StaticFieldB");
			staticTileActivity[0]=MakeStaticTexture(kStaticTileCount,kStaticTileCount,DXGI_FORMAT_R32_UINT,"SnowDeformation::StaticActivityA");
			staticTileActivity[1]=MakeStaticTexture(kStaticTileCount,kStaticTileCount,DXGI_FORMAT_R32_UINT,"SnowDeformation::StaticActivityB");
			staticFieldValid=false;
		}
		if (!staticTileList) {
			constexpr uint32_t count = kStaticTileCount * kStaticTileCount;
			auto list = std::make_unique<StructuredBuffer>(StructuredBufferDesc<uint32_t>(uint64_t(count), true, false), count, "SnowDeformation::StaticTiles");
			list->CreateSRV();
			list->CreateUAV();
			staticTileList = std::move(list);
		}
		if (!staticDispatchArgs || !staticDispatchArgsUAV) {
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = 16;
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			desc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			staticDispatchArgs = nullptr;
			staticDispatchArgsUAV = nullptr;
			DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, staticDispatchArgs.put()));
			D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_TYPELESS;
			view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			view.Buffer.NumElements = 4;
			view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			DX::ThrowIfFailed(globals::d3d::device->CreateUnorderedAccessView(staticDispatchArgs.get(), &view, staticDispatchArgsUAV.put()));
		}
		if (!staticContacts)
			staticContacts=MakeStaticTexture(kMaxCandidates,5+16*3,DXGI_FORMAT_R32G32B32A32_FLOAT,"SnowDeformation::StaticContacts");
		if (!staticConvexBuffer) {
			staticConvexBuffer=std::make_unique<StructuredBuffer>(StructuredBufferDesc<StaticConvexData>(uint64_t(kMaxCandidates),false,true),kMaxCandidates,"SnowDeformation::StaticConvex");
			staticConvexBuffer->CreateSRV();
		}
		if (!staticSelection)
			staticSelection = MakeStaticTexture(kMaxCandidates,1,DXGI_FORMAT_R32_UINT,"SnowDeformation::StaticSelection");
		if (!staticConstants) {
			staticConstants=std::make_unique<ConstantBuffer>(ConstantBufferDesc<StaticParams>(),"SnowDeformation::StaticParams");
			staticDrawConstants=std::make_unique<ConstantBuffer>(ConstantBufferDesc<StaticParams>(),"SnowDeformation::StaticDrawParams");
			staticStampConstants=std::make_unique<ConstantBuffer>(ConstantBufferDesc<StaticStampParams>(),"SnowDeformation::StaticStamps");
		}
		const auto compile=[](winrt::com_ptr<ID3D11ComputeShader>& shader,const wchar_t* path,const std::vector<std::pair<const char*,const char*>>& defines={}) {
			if (!shader) shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(path,defines,"cs_5_0")));
			if (!shader)
				logger::error("[SnowDeformation] Static compute shader unavailable: {}", Util::WStringToString(path));
			return bool(shader);
		};
		if (capture.classified && !staticCaptureValidation) {
			staticCaptureValidation=MakeStaticTexture(1,1,DXGI_FORMAT_R32_UINT,"SnowDeformation::CaptureValidation");
			auto staging=staticCaptureValidation->desc;
			staging.Usage=D3D11_USAGE_STAGING; staging.BindFlags=0; staging.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
			DX::ThrowIfFailed(globals::d3d::device->CreateTexture2D(&staging,nullptr,staticCaptureReadback.put()));
		}
		std::vector<std::pair<const char*,const char*>> defines;
		if (updateSkylighting) defines.push_back({"SKYLIGHTING","1"});
		if (!compile(staticLinksCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticLinksCS.hlsl") || !compile(staticSummaryCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticSummaryCS.hlsl") || !compile(staticRawSummaryCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticSummaryCS.hlsl",{{"SD_RAW_SUMMARY","1"}}) || !compile(staticClassCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticClassCS.hlsl") || !compile(staticPlaneCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticSurfaceCS.hlsl") || !compile(staticEdgeCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticEdgeCS.hlsl") || !compile(staticSelectionCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticSelectCS.hlsl") || !compile(staticContactCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticContactCS.hlsl") || !compile(staticCoverageEdgeCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticCoverageEdgeCS.hlsl") || !compile(staticRaiseCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticRaiseCS.hlsl",defines) || !compile(staticTileCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticTilesCS.hlsl") || !compile(staticFieldCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticFieldCS.hlsl")) {
			staticFailed=true;
			ResetStaticField();
			return;
		}
		StaticParams params{};
		params.projection=capture.projection;
		DirectX::XMFLOAT4X4 projection{}, inverse{};
		std::memcpy(&projection,&capture.projection,sizeof(projection));
		DirectX::XMVECTOR determinant;
		DirectX::XMStoreFloat4x4(&inverse,DirectX::XMMatrixInverse(&determinant,DirectX::XMLoadFloat4x4(&projection)));
		if (!std::isfinite(DirectX::XMVectorGetX(determinant)) || std::abs(DirectX::XMVectorGetX(determinant))<1e-20f) {
			staticFieldStatus = "Invalid capture projection";
			return;
		}
		std::memcpy(&params.inverse,&inverse,sizeof(inverse));
		params.eye={capture.eye.x,capture.eye.y,capture.eye.z,1};
		params.player={a_position.x,a_position.y,std::clamp(settings.BlanketHeight,0.0f,kMaxBlanketHeight),a_decay};
		const auto fieldOrigin = [](float coordinate) {
			return (static_cast<int32_t>(std::floor(coordinate / (kStaticFieldCell * kStaticTileSize))) - static_cast<int32_t>(kStaticTileCount / 2)) * static_cast<int32_t>(kStaticTileSize);
		};
		const std::array<int32_t,2> origin={fieldOrigin(a_position.x),fieldOrigin(a_position.y)};
		params.origin={origin[0]*kStaticFieldCell,origin[1]*kStaticFieldCell,staticFieldOrigin[0]*kStaticFieldCell,staticFieldOrigin[1]*kStaticFieldCell};
		params.snapshot={snapshotEye.x,snapshotEye.y,snapshotEye.z,staticFieldValid?1.0f:0.0f};
		auto& sky=globals::features::skylighting;
		const bool probes=a_skylighting && sky.texProbeCoverage && sky.texZenithOcclusion;
		params.drawOffset.w=probes?1.0f:0.0f;
		params.drawOffset.x=capture.classified?1.0f:0.0f;
		params.tuning={kStaticResidual,0.05f,kStaticMatch,kStaticFieldCell};
		staticConstants->Update(params);
		StaticStampParams stamps{};
		std::vector<StaticConvexData> convexData(kMaxCandidates);
		uint32_t count=0;
		for (const auto& stamp:frameStamps) {
			if (count>=kMaxCandidates) break;
			const bool staticCandidate = stamp.staticContact && (stamp.kind==kKindPress || stamp.kind==kKindWade);
			stamps.metadata[count]={std::bit_cast<float>(static_cast<uint32_t>(stamp.owner)),stamp.landscapeCandidate?1.0f:0.0f,staticCandidate?1.0f:0.0f,0.0f};
			stamps.points[count]={static_cast<float>(stamp.x),static_cast<float>(stamp.y),stamp.supportZ,stamp.radius};
			stamps.shapes[count]={stamp.forwardX,stamp.forwardY,stamp.halfWidth,stamp.depth};
			stamps.rims[count]={stamp.rim,0,0,0};
			stamps.capsuleA[count]=stamp.capsuleA;
			stamps.capsuleB[count]=stamp.capsuleB;
			stamps.motion[count]=changed ? PackedFloat4{} : stamp.staticMotion;
			stamps.previousA[count]=stamp.previousCapsuleA;
			stamps.previousB[count]=stamp.previousCapsuleB;
			convexData[count]=stamp.convex;
			if (changed) convexData[count].previousOrigin.w=0;
			++count;
		}
		stamps.control.x=static_cast<float>(count);
		staticStampConstants->Update(stamps);
		if (count) staticConvexBuffer->Update(convexData.data(),convexData.size()*sizeof(StaticConvexData));
		CS_GPU_PASS("SnowDeformation::StaticField");
		auto* context=globals::d3d::context;
		ID3D11Buffer* buffers[2]={staticConstants->CB(),staticStampConstants->CB()};
		ID3D11Buffer* shared[2]={sharedSnapshot.get(),featureSnapshot.get()};
		ID3D11Buffer* live[2]={globals::state->sharedDataCB->CB(),globals::state->featureDataCB->CB()};
		ID3D11SamplerState* sampler=linearSampler.get();
		context->CSSetConstantBuffers(1,2,buffers);
		context->CSSetConstantBuffers(5,2,shared);
		context->CSSetSamplers(0,1,&sampler);
		const SKSE::stl::scope_exit restoreCompute([&]() noexcept {
			ID3D11ShaderResourceView* nullInputs[9]={};
			ID3D11UnorderedAccessView* nullOutputs[2]={};
			ID3D11Buffer* nullBuffers[2]={};
			context->CSSetShaderResources(0,9,nullInputs);
			context->CSSetUnorderedAccessViews(0,2,nullOutputs,nullptr);
			context->CSSetConstantBuffers(1,2,nullBuffers);
			context->CSSetConstantBuffers(5,2,live);
			context->CSSetShader(nullptr,nullptr,0);
		});
		const auto dispatch=[&](ID3D11ComputeShader* shader,ID3D11ShaderResourceView** srvs,uint32_t n,Texture2D& out,uint32_t w,uint32_t h) {
			context->CSSetShaderResources(0,n,srvs);
			auto* uav=out.uav.get();
			context->CSSetUnorderedAccessViews(0,1,&uav,nullptr);
			context->CSSetShader(shader,nullptr,0);
			context->Dispatch((w+7)/8,(h+7)/8,1);
			ID3D11ShaderResourceView* nulls[8]={};
			uav=nullptr;
			context->CSSetShaderResources(0,8,nulls);
			context->CSSetUnorderedAccessViews(0,1,&uav,nullptr);
		};
		if (changed) {
			CS_GPU_PASS("SnowDeformation::StaticSurfaceProcessing");
			ID3D11ShaderResourceView* depth[3]={capture.depth[0]->srv.get(),capture.depth[1]?capture.depth[1]->srv.get():nullptr,capture.depth[2]?capture.depth[2]->srv.get():nullptr};
			if (capture.classified && compile(staticClassifiedCS,L"Data\\Shaders\\SnowDeformation\\SnowDeformationStaticClassCS.hlsl",{{"SD_CLASSIFIED_CAPTURE","1"}})) {
				const UINT zero[4]={};
				context->ClearUnorderedAccessViewUint(staticCaptureValidation->uav.get(),zero);
				auto* validation=staticCaptureValidation->uav.get();
				context->CSSetUnorderedAccessViews(1,1,&validation,nullptr);
				ID3D11ShaderResourceView* inputs[2]={depth[0],capture.classification->srv.get()};
				dispatch(staticClassifiedCS.get(),inputs,2,*staticClass,width,height);
				validation=nullptr;
				context->CSSetUnorderedAccessViews(1,1,&validation,nullptr);
				if (!staticValidationPending) {
					context->CopyResource(staticCaptureReadback.get(),staticCaptureValidation->resource.get());
					staticValidationPending=true;
				}
			} else if (!capture.classified) {
				dispatch(staticClassCS.get(),depth,3,*staticClass,width,height);
			} else {
				staticClassifiedDisabled=true;
				capture.ready=false;
				staticCaptureDirty.store(true,std::memory_order_release);
				return;
			}
			ID3D11ShaderResourceView* classes[2]={depth[0],staticClass->srv.get()};
			dispatch(staticPlaneCS.get(),classes,2,*staticPlane,width,height);
			ID3D11ShaderResourceView* linkInputs[3]={depth[0],staticClass->srv.get(),staticPlane->srv.get()};
			dispatch(staticLinksCS.get(),linkInputs,3,*staticLinks,width,height);
			// Local relaxation cannot cross incompatible surfaces. Limit the certified
			// distance to the radius actually visited by the fixed iteration budget.
			const float nativeStep = std::min(2.0f * std::hypot(inverse._11, inverse._12) / static_cast<float>(width),
				2.0f * std::hypot(inverse._21, inverse._22) / static_cast<float>(height));
			const auto edgeIterations = static_cast<uint32_t>(std::clamp(std::ceil(96.0f / std::max(std::isfinite(nativeStep) ? nativeStep : 0.01f, 0.01f)), 1.0f, 32.0f));
			for (uint32_t iteration=0; iteration<edgeIterations; iteration+=4) {
				ID3D11ShaderResourceView* edgeInputs[3]={staticLinks->srv.get(),nullptr,staticPlane->srv.get()};
				dispatch(staticEdgeCS.get(),edgeInputs,3,*staticPlaneScratch,width,height);
				std::swap(staticPlane,staticPlaneScratch);
			}
		}
		ID3D11ShaderResourceView* raiseInputs[8]={capture.depth[0]->srv.get(),staticClass->srv.get(),staticPlane->srv.get(),globals::features::snowCover.views[6].get(),probes?sky.texProbeArray->srv.get():nullptr,probes?sky.texProbeCoverage->srv.get():nullptr,probes?sky.texZenithOcclusion->srv.get():nullptr,capture.classified?capture.classification->srv.get():nullptr};
		// Preserve the last published raise; the old field and its activity mask
		// already survive in the other ping-pong slot. Never sample a changed
		// capture with its previous projection or class/plane data.
		staticHistoryValid = consecutive && (!changed || staticHistoryChangedCapture);
		staticPreviousOrigin = staticFieldOrigin;
		// Geometry and material settings are stable much longer than actor contacts.
		// Bound the environmental lag to four updates; movement/settings force an
		// immediate refresh. Contacts, decay and history still advance every frame.
		const auto& cover=globals::features::snowCover;
		uint64_t settingsKey=14695981039346656037ull;
		const auto hashBytes=[&](const auto& value) {
			const auto* bytes=reinterpret_cast<const unsigned char*>(&value);
			for (size_t i=0;i<sizeof(value);++i) { settingsKey^=bytes[i]; settingsKey*=1099511628211ull; }
		};
		hashBytes(cover.settings);
		hashBytes(cover.wsettings);
		const auto moved=[](const RE::NiPoint3& a,const RE::NiPoint3& b) {
			return std::max({std::abs(a.x-b.x),std::abs(a.y-b.y),std::abs(a.z-b.z)})>=kStaticCoverageMove;
		};
		const bool refreshRaise=changed || !staticRaiseValid || !consecutive || frameIndex-staticRaiseFrame>=kStaticCoverageInterval ||
			moved(a_position,staticRaisePlayer) || moved(snapshotEye,staticRaiseCamera) || params.player.z!=staticRaiseHeight || probes!=staticRaiseProbes || settingsKey!=staticRaiseSettingsKey;
		staticHistorySameRaise=!refreshRaise;
		if (refreshRaise) {
			CS_GPU_PASS("SnowDeformation::StaticCoverage");
			const bool canReuse=staticRaiseValid && consecutive && !changed;
			params.previousEye.w=canReuse?1.0f:0.0f;
			staticConstants->Update(params);
			std::swap(staticRaise, staticPreviousRaise);
			std::swap(staticRawRaise, staticPreviousRaw);
			dispatch(staticRaiseCS.get(),raiseInputs,8,*staticRawRaise,width,height);
			const auto summarize=[&](Texture2D& source) {
				ID3D11ShaderResourceView* inputs[3]={source.srv.get(),staticClass->srv.get(),staticPlane->srv.get()};
				// The summary shader consumes 16x16 source texels per 8x8 group.
				dispatch(staticSummaryCS.get(),inputs,3,*staticSummary,staticSummary->desc.Width*8,staticSummary->desc.Height*8);
			};
			ID3D11ShaderResourceView* rawInputs[4]={staticRawRaise->srv.get(),staticClass->srv.get(),staticPlane->srv.get(),canReuse?staticPreviousRaw->srv.get():nullptr};
			dispatch(staticRawSummaryCS.get(),rawInputs,4,*staticSummary,staticSummary->desc.Width*8,staticSummary->desc.Height*8);
			ID3D11ShaderResourceView* coverageInputs[7]={raiseInputs[0],raiseInputs[1],raiseInputs[2],staticRawRaise->srv.get(),staticLinks->srv.get(),staticSummary->srv.get(),canReuse?staticPreviousRaise->srv.get():nullptr};
			dispatch(staticCoverageEdgeCS.get(),coverageInputs,7,*staticRaise,width,height);
			summarize(*staticRaise);
			staticRaiseFrame=frameIndex;
			staticRaisePlayer=a_position;
			staticRaiseCamera=snapshotEye;
			staticRaiseHeight=params.player.z;
			staticRaiseProbes=probes;
			staticRaiseSettingsKey=settingsKey;
			staticRaiseValid=true;
		}
		if (count) {
			CS_GPU_PASS("SnowDeformation::StaticContacts");
			ID3D11ShaderResourceView* contactInputs[5]={raiseInputs[0],raiseInputs[1],raiseInputs[2],staticRaise->srv.get(),staticConvexBuffer->SRV()};
			dispatch(staticContactCS.get(),contactInputs,5,*staticContacts,count,1);
		}
		ID3D11ShaderResourceView* selectionInputs[1]={staticContacts->srv.get()};
		dispatch(staticSelectionCS.get(),selectionInputs,1,*staticSelection,1,1);
		// Each tile belongs to a world-space slot modulo the fixed texture size.
		// Ping-pong activity masks certify which texels in each texture are live.
		// A retired or newly exposed slot never samples stale field data.
		const uint32_t nextField = 1 - staticFieldIndex;
		const UINT zeros[4] = {};
		context->ClearUnorderedAccessViewUint(staticTileActivity[nextField]->uav.get(), zeros);
		if (!staticFieldValid)
			context->ClearUnorderedAccessViewUint(staticTileActivity[staticFieldIndex]->uav.get(), zeros);
		const uint32_t args[4] = { 0, 16, 1, 0 };
		context->UpdateSubresource(staticDispatchArgs.get(), 0, nullptr, args, 0, 0);
		ID3D11ShaderResourceView* tileInputs[3] = { staticTileActivity[staticFieldIndex]->srv.get(), staticContacts->srv.get(), staticSelection->srv.get() };
		ID3D11UnorderedAccessView* tileOutputs[2] = { staticTileList->UAV(), staticDispatchArgsUAV.get() };
		context->CSSetShaderResources(0, 3, tileInputs);
		context->CSSetUnorderedAccessViews(0, 2, tileOutputs, nullptr);
		context->CSSetShader(staticTileCS.get(), nullptr, 0);
		context->Dispatch(kStaticTileCount / 8, kStaticTileCount / 8, 1);
		ID3D11ShaderResourceView* nullTileInputs[3] = {};
		ID3D11UnorderedAccessView* nullTileOutputs[2] = {};
		context->CSSetShaderResources(0, 3, nullTileInputs);
		context->CSSetUnorderedAccessViews(0, 2, nullTileOutputs, nullptr);
		ID3D11ShaderResourceView* fieldInputs[9] = { raiseInputs[0], raiseInputs[1], raiseInputs[2], staticRaise->srv.get(), staticField[staticFieldIndex]->srv.get(), staticContacts->srv.get(), staticTileActivity[staticFieldIndex]->srv.get(), staticTileList->SRV(), staticSelection->srv.get() };
		ID3D11UnorderedAccessView* fieldOutputs[2] = { staticField[nextField]->uav.get(), staticTileActivity[nextField]->uav.get() };
		context->CSSetShaderResources(0, 9, fieldInputs);
		context->CSSetUnorderedAccessViews(0, 2, fieldOutputs, nullptr);
		context->CSSetShader(staticFieldCS.get(), nullptr, 0);
		{
			CS_GPU_PASS("SnowDeformation::StaticImpressionTiles");
			context->DispatchIndirect(staticDispatchArgs.get(), 0);
		}
		ID3D11ShaderResourceView* nullFieldInputs[9] = {};
		context->CSSetShaderResources(0, 9, nullFieldInputs);
		context->CSSetUnorderedAccessViews(0, 2, nullTileOutputs, nullptr);
		staticFieldIndex = nextField;
		ID3D11Buffer* nullBuffers[2]={};
		context->CSSetConstantBuffers(1,2,nullBuffers);
		context->CSSetConstantBuffers(5,2,live);
		context->CSSetShader(nullptr,nullptr,0);
		staticFieldOrigin=origin;
		staticFieldValid=true;
		staticSnapshotFrame=frameIndex;
		staticReady=true;
		staticFieldStatus = "Ready (capture and field dispatched)";
		staticSelectionValid=true;
		++fieldSerial;
		staticGatherReady.store(true,std::memory_order_relaxed);
	} catch (const std::exception& e) {
		staticFailed=true;
		ResetStaticField();
		logger::error("[SnowDeformation] Static field unavailable: {}",e.what());
	}
}

RE::BSShaderProperty::RenderPassArray* SnowDeformation::StaticLightingPasses::thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry, uint32_t mode, RE::BSGraphics::BSShaderAccumulator* accumulator)
{
	auto* passes=func(property,geometry,mode,accumulator);
	auto& self=globals::features::snowDeformation;
	if (!passes || !property || !geometry || !self.loaded || !StaticGeometry(geometry) || Util::PrecipitationCapture::currentPurpose != Util::PrecipitationCapture::Purpose::None)
		return passes;
	constexpr uint32_t lightingStart=0x4800002D;
	std::vector<std::pair<RE::BSShader*,uint32_t>> descriptors;
	for (auto* pass=passes->head;pass;pass=pass->next) {
		if (pass->shader && pass->shader->shaderType.get()==RE::BSShader::Type::Lighting && pass->passEnum>=lightingStart)
			descriptors.emplace_back(pass->shader,pass->passEnum-lightingStart);
	}
	if (descriptors.empty()) return passes;
	self.staticPlansCollected.fetch_add(1, std::memory_order_relaxed);
	const auto frame=globals::state->frameCount;
	std::scoped_lock lock(self.staticPassLock);
	if (self.staticPassPlans.size() >= 32768 && !self.staticPassPlans.contains(geometry)) return passes;
	auto& plan=self.staticPassPlans[geometry];
	const auto flags=property->flags.underlying();
	if (plan.frame!=frame || plan.property!=property || plan.material!=property->material || plan.flags!=flags)
		plan={frame,property,property->material,flags,{}};
	for (const auto& descriptor:descriptors)
		if (std::find(plan.descriptors.begin(),plan.descriptors.end(),descriptor)==plan.descriptors.end()) plan.descriptors.push_back(descriptor);
	return passes;
}

bool SnowDeformation::CachedStaticPixelCompatible(const DecalShaders& shaders, ID3D11PixelShader* pixel)
{
	if (!pixel || !shaders.ds || !shaders.domainBytecode) return false;
	const auto key=std::pair{shaders.ds.get(),pixel};
	if (const auto found=staticPixelLayouts.find(key); found!=staticPixelLayouts.end()) return found->second.valid;
	if (staticPixelLayouts.size()>=2048) staticPixelLayouts.clear();
	winrt::com_ptr<ID3D11PixelShader> retained;
	retained.copy_from(pixel);
	const bool valid=StaticPixelCompatible(pixel,shaders.domainBytecode.get());
	staticPixelLayouts.emplace(key,StaticPixelLayout{std::move(retained),valid});
	return valid;
}

bool SnowDeformation::ValidateStaticPreflight(RE::BSRenderPass* pass,bool lighting)
{
	if (!pass || !pass->geometry || !pass->shaderProperty) return false;
	const auto frame=globals::state->frameCount;
	const auto flags=pass->shaderProperty->flags.underlying();
	auto found=staticFrameRoutes.find(pass->geometry);
	if (found==staticFrameRoutes.end()) {
		StaticPassPlan plan;
		{
			std::scoped_lock lock(staticPassLock);
			const auto pending=staticPassPlans.find(pass->geometry);
			if (pending==staticPassPlans.end() || pending->second.frame!=frame || pending->second.property!=pass->shaderProperty || pending->second.material!=pass->shaderProperty->material || pending->second.flags!=flags) {
				++debug.staticNoPlan;
				return false;
			}
			plan=pending->second;
		}
		StaticFrameRoute route{frame,pass->shaderProperty,pass->shaderProperty->material,flags,true,{}};
		for (const auto& [shader,raw]:plan.descriptors) {
			const auto permutationKey=std::pair{shader,raw};
			if (const auto cached=staticFrameVariants.find(permutationKey); cached!=staticFrameVariants.end()) {
				route.descriptors.insert(route.descriptors.end(),cached->second.begin(),cached->second.end());
				continue;
			}
			std::array<std::pair<uint32_t,uint32_t>,2> variants{};
			for (const bool deferred:{false,true}) {
				uint32_t vs=raw,ps=raw;
				globals::state->ModifyShaderLookup(*shader,vs,ps,deferred);
				if (!deferred) ps &= ~static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::Deferred);
				const auto* vertex=globals::shaderCache->GetVertexShader(*shader,vs);
				const auto* pixel=globals::shaderCache->GetPixelShader(*shader,ps);
				const auto* variant=vertex?DecalShadersForSource(vertex,true,true):nullptr;
				if (!variant || !pixel || !CachedStaticPixelCompatible(*variant,reinterpret_cast<ID3D11PixelShader*>(pixel->shader))) {
					++debug.staticVariantRejects;
					route.valid=false;
					break;
				}
				variants[deferred?1:0]={vs,ps};
			}
			if (!route.valid) break;
			staticFrameVariants.emplace(permutationKey,variants);
			route.descriptors.insert(route.descriptors.end(),variants.begin(),variants.end());
		}
		found=staticFrameRoutes.emplace(pass->geometry,std::move(route)).first;
	}
	const auto& route=found->second;
	if (!route.valid || route.frame!=frame || route.property!=pass->shaderProperty || route.material!=pass->shaderProperty->material || route.flags!=flags) return false;
	if (!lighting) return true;
	const auto* state=globals::state;
	const bool matches = std::find(route.descriptors.begin(),route.descriptors.end(),std::pair{state->modifiedVertexDescriptor,state->modifiedPixelDescriptor})!=route.descriptors.end();
	if (!matches) ++debug.staticDescriptorRejects;
	return matches;
}

bool SnowDeformation::BeginStaticDraw(RE::BSRenderPass* a_pass, DrawKind a_kind)
{
	if (!staticReady || staticSnapshotFrame != frameIndex || !IsSnowCoverActive() || !a_pass || !a_pass->geometry || !StaticEligible(a_pass->geometry) || IsReflectionPass() || globals::state->isMapMenuOpen || IsLightingBlocked(a_pass->geometry))
		return false;
	++debug.staticEligibleDraws;
	const auto& bound = a_pass->geometry->worldBound;
	const auto& centre = staticCaptures[staticCaptureIndex].centre;
	if (std::max(std::abs(bound.center.x - centre.x), std::abs(bound.center.y - centre.y)) > kBlanketFadeEnd + bound.radius)
		return false;
	auto* state = globals::state;
	if (!state->currentShader)
		return false;
	const bool lighting = a_kind == DrawKind::Lighting;
	winrt::com_ptr<ID3D11PixelShader> boundPS;
	if (!ValidateStaticPreflight(a_pass,lighting)) return false;
	if (lighting) {
		if (state->currentShader->shaderType.get() != RE::BSShader::Type::Lighting || !state->customPixelShader) {
			if (staticPrepassRouted.contains(a_pass->geometry)) {
				debug.layoutRejects++;
				BlockLighting(a_pass->geometry);
			}
			staticLightingSeen.erase(a_pass->geometry);
			return false;
		}
		globals::d3d::context->PSGetShader(boundPS.put(), nullptr, nullptr);
		if (boundPS.get() != reinterpret_cast<ID3D11PixelShader*>(state->customPixelShader->shader)) {
			if (staticPrepassRouted.contains(a_pass->geometry)) {
				debug.layoutRejects++;
				BlockLighting(a_pass->geometry);
			}
			staticLightingSeen.erase(a_pass->geometry);
			return false;
		}
	} else {
		if (state->currentShader->shaderType.get() != RE::BSShader::Type::Utility)
			return false;
		if (a_kind == DrawKind::Depth) {
			if (!inZPrepass || !IsCameraDepthTechnique(state->modifiedVertexDescriptor))
				return false;
		} else if (a_kind == DrawKind::Shadow) {
			if (!settings.DisplaceShadows || !IsShadowTechnique(state->modifiedVertexDescriptor))
				return false;
		} else
			return false;
	}
	winrt::com_ptr<ID3D11VertexShader> boundShader;
	globals::d3d::context->VSGetShader(boundShader.put(), nullptr, nullptr);
	const auto* shaders = boundShader ? DecalShadersFor(boundShader.get(), true, lighting) : nullptr;
	if (!shaders) {
		if (lighting)
			staticLightingSeen.erase(a_pass->geometry);
		return false;
	}
	if (lighting) {
		if (!CachedStaticPixelCompatible(*shaders,boundPS.get())) {
			staticLightingSeen.erase(a_pass->geometry);
			if (staticPrepassRouted.contains(a_pass->geometry)) {
				debug.layoutRejects++;
				BlockLighting(a_pass->geometry);
			}
			return false;
		}
		staticLightingSeen[a_pass->geometry] = { a_pass->shaderProperty, a_pass->shaderProperty->material, a_pass->shaderProperty->flags.underlying(), frameIndex };
		if (!staticPrepassRouted.contains(a_pass->geometry) || prepassRejected.contains(a_pass->geometry))
			return false;
	}
	const bool clamped = a_kind == DrawKind::Shadow && (state->modifiedVertexDescriptor & static_cast<uint32_t>(RE::BSUtilityShader::Flags::RenderShadowmapClamped)) != 0;
	if (clamped || !PrepareCamera(a_kind, false))
		return false;
	allowedShaderCount = 1;
	allowedShaders[0] = boundShader.get();
	activeHS = shaders->hs.get();
	activeDS = shaders->ds.get();
	activeKind = a_kind;
	activeGeometry = a_pass->geometry;
	staticDraw = true;
	drawActive = true;
	return true;
}

void SnowDeformation::UpdateStaticDrawConstants()
{
	if (!staticReady || staticSnapshotFrame != frameIndex)
		return;
	const auto& capture=staticCaptures[staticCaptureIndex];
	StaticParams params{};
	params.projection=capture.projection;
	DirectX::XMFLOAT4X4 projection{}, inverse{};
	std::memcpy(&projection,&capture.projection,sizeof(projection));
	DirectX::XMStoreFloat4x4(&inverse,DirectX::XMMatrixInverse(nullptr,DirectX::XMLoadFloat4x4(&projection)));
	std::memcpy(&params.inverse,&inverse,sizeof(inverse));
	params.eye={capture.eye.x,capture.eye.y,capture.eye.z,1};
	params.origin={staticFieldOrigin[0]*kStaticFieldCell,staticFieldOrigin[1]*kStaticFieldCell,staticPreviousOrigin[0]*kStaticFieldCell,staticPreviousOrigin[1]*kStaticFieldCell};
	params.snapshot.w=staticHistoryValid?1.0f:0.0f;
	const auto& previousProjection=staticHistoryChangedCapture?staticHistoryProjection:capture.projection;
	const auto& previousEye=staticHistoryChangedCapture?staticHistoryEye:capture.eye;
	params.previousProjection=previousProjection;
	std::memcpy(&projection,&previousProjection,sizeof(projection));
	DirectX::XMStoreFloat4x4(&inverse,DirectX::XMMatrixInverse(nullptr,DirectX::XMLoadFloat4x4(&projection)));
	std::memcpy(&params.previousInverse,&inverse,sizeof(inverse));
	params.previousEye={previousEye.x,previousEye.y,previousEye.z,staticHistorySameRaise && !staticHistoryChangedCapture ? 1.0f : 0.0f};
	const auto& pos=globals::game::frameBufferCached.GetCameraPosAdjust();
	params.drawOffset={pos.x-capture.eye.x,pos.y-capture.eye.y,pos.z-capture.eye.z,0};
	params.tuning={kStaticResidual,0.05f,kStaticMatch,kStaticFieldCell};
	staticDrawConstants->Update(params);
}

void SnowDeformation::BindStaticDrawResources()
{
	if (!staticReady || staticSnapshotFrame != frameIndex) {
		ID3D11Buffer* nullBuffer = nullptr;
		ID3D11ShaderResourceView* nullViews[5] = {};
		globals::d3d::context->DSSetConstantBuffers(1, 1, &nullBuffer);
		globals::d3d::context->DSSetShaderResources(5, 5, nullViews);
		globals::d3d::context->HSSetConstantBuffers(1, 1, &nullBuffer);
		globals::d3d::context->HSSetShaderResources(5, 5, nullViews);
		globals::d3d::context->HSSetShaderResources(10, 1, nullViews);
		globals::d3d::context->HSSetShaderResources(17, 1, nullViews);
		globals::d3d::context->DSSetShaderResources(10, 4, nullViews);
		globals::d3d::context->DSSetShaderResources(14, 3, nullViews);
		return;
	}
	const auto& capture = staticCaptures[staticCaptureIndex];
	auto* context=globals::d3d::context;
	auto* cb=staticDrawConstants->CB();
	ID3D11ShaderResourceView* views[6]={capture.depth[0]->srv.get(),staticClass->srv.get(),staticPlane->srv.get(),staticRaise->srv.get(),staticField[staticFieldIndex]->srv.get(),staticTileActivity[staticFieldIndex]->srv.get()};
	context->DSSetConstantBuffers(1,1,&cb);
	context->DSSetShaderResources(5,6,views);
	ID3D11ShaderResourceView* history[6] = {};
	if (staticDraw && activeKind == DrawKind::Lighting && staticHistoryValid) {
		history[0] = (staticHistorySameRaise ? staticRaise : staticPreviousRaise)->srv.get();
		history[1] = staticField[1-staticFieldIndex]->srv.get();
		history[2] = staticTileActivity[1-staticFieldIndex]->srv.get();
		history[3] = staticHistoryChangedCapture ? staticHistoryDepth->srv.get() : capture.depth[0]->srv.get();
		history[4] = staticHistoryChangedCapture ? staticHistoryClass->srv.get() : staticClass->srv.get();
		history[5] = staticHistoryChangedCapture ? staticHistoryPlane->srv.get() : staticPlane->srv.get();
	}
	context->DSSetShaderResources(11,6,history);
	if (staticDraw) {
		context->HSSetConstantBuffers(1,1,&cb);
		context->HSSetShaderResources(5,6,views);
		auto* summary=staticSummary->srv.get();
		context->HSSetShaderResources(17,1,&summary);
	}
}
