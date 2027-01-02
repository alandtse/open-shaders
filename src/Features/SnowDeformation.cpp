#include "SnowDeformation.h"
#include "EngineFixes/LandscapeSeamsFix.h"
#include "Features/SnowMeshClearance.h"
#include "Features/SnowTransport.h"
#include "Utils/DebugSection.h"
#include "Utils/LandscapeMaterialWeights.h"
#include <bit>

#include "Features/ExtendedMaterials.h"
#include "Features/Skylighting.h"
#include "Features/SnowCover.h"
#include "Features/TerrainBlending.h"
#include "Features/Upscaling.h"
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
#include "Utils/StringUtils.h"
#include "Utils/UI.h"
#include "Utils/VersionedRelocation.h"

#include "RE/B/bhkPickData.h"

#include <DirectXPackedVector.h>
#include <bit>
#include <cctype>
#include <cstring>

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
	constexpr uint64_t kObjectScanFrames = 1;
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
	constexpr float kActorFallbackMinBoundWidth = 8.0f;
	constexpr float kActorFallbackMaxBoundWidth = 96.0f;
	constexpr float kActorFallbackRadiusScale = 0.25f;
	constexpr float kProbeSpan = 0.5f;
	constexpr float kSinkResponse = 0.12f;
	constexpr float kSinkHold = 0.6f;
	constexpr float kMinSink = 0.05f;
	constexpr float kMaxSink = 64.0f;
	constexpr float kBlanketFadeStart = 3072.0f;
	constexpr float kBlanketFadeEnd = 3968.0f;
	constexpr float kBlanketSpacing = 16.0f;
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
		PackedFloat4 MaterialOrigin;
		PackedFloat4 SurfaceResponse[8];
		PackedFloat4 Stamps[SnowDeformation::kMaxStamps];
		PackedFloat4 StampShape[SnowDeformation::kMaxStamps];
		PackedFloat4 StampMotion[SnowDeformation::kMaxStamps];
		PackedFloat4 StampSurface[SnowDeformation::kMaxStamps];
		PackedFloat4 StampBounds[SnowDeformation::kMaxStamps];
	};
	STATIC_ASSERT_ALIGNAS_16(UpdateParams);
}

struct alignas(16) SnowDeformation::DrawParams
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
	PackedFloat4 BlanketFade;
	PackedFloat4 DetailParams;
	PackedFloat4 MaterialOrigin;
	PackedFloat4 InverseRow0R;
	PackedFloat4 InverseRow1R;
	PackedFloat4 InverseRow2R;
	PackedFloat4 TranslationR;
	PackedFloat4 DepthColumnR;
	PackedFloat4 WindowOffsetR;
	PackedFloat4 EyePositionR;
};

namespace
{
	struct alignas(16) HeightOverlayParams
	{
		float2 OverlayCenter{};
		float OverlayHalfExtent = 0.0f;
		float OverlayTexelSize = 0.0f;
		float2 FineOrigin{};
		uint32_t OverlayDimension = 0;
		float MissingHeight = Feature::HeightFieldOverlayContext{}.missingHeight;
	};
	STATIC_ASSERT_ALIGNAS_16(HeightOverlayParams);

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

	bool ParseLayout(const void* a_bytecode, size_t a_size, std::vector<ParsedElement>& a_elements)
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
			const bool osgn = std::memcmp(tag, "OSGN", 4) == 0;
			const bool osg5 = std::memcmp(tag, "OSG5", 4) == 0;
			const bool osg1 = std::memcmp(tag, "OSG1", 4) == 0;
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

	bool GenerateDecalLayout(const std::vector<ParsedElement>& a_elements, std::string& a_layout, std::string& a_outLayout, std::string& a_fields, std::string& a_world, std::string& a_worldPosition, bool& a_hasDistances)
	{
		bool position = false;
		for (size_t i = 0; i < a_elements.size(); ++i) {
			const auto& element = a_elements[i];
			const int components = std::popcount(static_cast<unsigned>(element.mask));
			if (components < 1)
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
			if (element.type == 3 && components >= 3 && _stricmp(element.name.c_str(), "POSITION") == 0 && (element.index == 1 || element.index == 2))
				a_world += std::format("output.{}.z += displacement;", field);
			if (element.type == 3 && components >= 3 && _stricmp(element.name.c_str(), "POSITION") == 0 && element.index == 1)
				a_worldPosition = field;
		}
		return position;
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

	float MeshCap(RE::TES* a_tes, float a_x, float a_y, float a_landZ, float a_height, bool a_requireClear = false)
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
		if (IsActorLayer(layer))
			return a_requireClear ? 0.0f : 1.0f;
		if (layer == RE::COL_LAYER::kTerrain || layer == RE::COL_LAYER::kGround)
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
			a_frame.axes[2][0] * x + a_frame.axes[2][1] * y + a_frame.axes[2][2] * z, 0.0f
		};
		float local[4];
		_mm_storeu_ps(local, direction.quad);
		const float origin = a_frame.origin[0] * x + a_frame.origin[1] * y + a_frame.origin[2] * z;
		a_low = (origin - a_frame.shape->GetMaximumProjection(RE::hkVector4{ -local[0], -local[1], -local[2], 0.0f })) * a_frame.scale;
		a_high = (origin + a_frame.shape->GetMaximumProjection(direction)) * a_frame.scale;
		return std::isfinite(a_low) && std::isfinite(a_high) && a_high >= a_low && a_high - a_low <= 256.0f;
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
				if (!SnowDeformationMath::ClipContactReach(points[i].z - radius, points[i + 1].z - radius, a_maxZ, low, high))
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
		a_out.halfLength = (hi - lo) * 0.5f;
		a_out.halfWidth = (sideHi - sideLo) * 0.5f;
		if (!IsFinite(a_out.centre) || !(a_out.halfLength > 0.0f) || !(a_out.halfWidth > 0.0f))
			return ContactProjection::Unsupported;
		if (a_out.halfWidth > a_out.halfLength) {
			std::swap(a_out.halfLength, a_out.halfWidth);
			a_out.forwardX = -fy;
			a_out.forwardY = fx;
		}
		// Estimate the downward support point from local support projections. For a flat
		// support face the symmetric derivative chooses a central representative; for a
		// unique low vertex it chooses that vertex rather than the planar bounds centre.
		constexpr float step = 0.001f;
		const auto downwardSupport = [&](float x, float y) {
			const float length = std::sqrt(x * x + y * y + 1.0f);
			const RE::hkVector4 direction{
				(frame.axes[0][0] * x + frame.axes[0][1] * y - frame.axes[0][2]) / length,
				(frame.axes[1][0] * x + frame.axes[1][1] * y - frame.axes[1][2]) / length,
				(frame.axes[2][0] * x + frame.axes[2][1] * y - frame.axes[2][2]) / length, 0.0f
			};
			return frame.shape->GetMaximumProjection(direction) * length;
		};
		const float supportX = (downwardSupport(step, 0.0f) - downwardSupport(-step, 0.0f)) / (2.0f * step);
		const float supportY = (downwardSupport(0.0f, step) - downwardSupport(0.0f, -step)) / (2.0f * step);
		if (!std::isfinite(supportX) || !std::isfinite(supportY))
			return ContactProjection::Unsupported;
		a_out.centre = RE::NiPoint3((frame.origin[0] + supportX) * frame.scale, (frame.origin[1] + supportY) * frame.scale, bottom);
		if (!IsFinite(a_out.centre) || !a_tes->GetLandHeight(a_out.centre, a_out.landZ) || !std::isfinite(a_out.landZ))
			return ContactProjection::Airborne;
		const float clearance = a_out.centre.z - a_out.landZ;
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

	// Object support is independent of terrain clearance, so airborne objects can still
	// be measured as they approach a raised blanket. Never use a sphere as a physics floor.
	bool ObjectShapeSupport(RE::bhkNiCollisionObject* a_object, ActorFootprint& a_out, RE::NiPoint3& a_stampCentre, float& a_height, float& a_area)
	{
		ShapeFrame frame;
		if (!LoadShapeFrame(a_object, frame))
			return false;
		if (frame.shape->type == RE::hkpShapeType::kCapsule) {
			const auto* capsule = static_cast<const RE::hkpCapsuleShape*>(frame.shape);
			const auto a = frame.ToWorld(capsule->vertexA);
			const auto b = frame.ToWorld(capsule->vertexB);
			const float radius = capsule->radius * frame.scale;
			const float span = std::hypot(b.x - a.x, b.y - a.y);
			if (!IsFinite(a) || !IsFinite(b) || !std::isfinite(radius) || radius <= 0.0f)
				return false;
			// Centre the full projected impression independently of the lowest support point.
			a_stampCentre = a + (b - a) * 0.5f;
			a_out.centre = std::abs(a.z - b.z) <= 0.01f ? a_stampCentre : (a.z < b.z ? a : b);
			a_out.centre.z = std::min(a.z, b.z) - radius;
			a_out.halfLength = SnowDeformationMath::ContactHalfLength(radius, span);
			a_out.halfWidth = radius;
			if (span > 1e-3f) {
				a_out.forwardX = (b.x - a.x) / span;
				a_out.forwardY = (b.y - a.y) / span;
			}
			a_height = std::abs(a.z - b.z) + 2.0f * radius;
			a_area = SnowDeformationMath::CapsuleFootprint(span, radius);
		} else {
			if (!ConvexActorShape(frame.shape))
				return false;
			float z0, z1;
			if (!ProjectionRange(frame, 0, 0, 1, z0, z1))
				return false;
			a_height = z1 - z0;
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
				return false;
			const float along = 0.5f * (lo + hi), across = 0.5f * (sideLo + sideHi);
			a_stampCentre = RE::NiPoint3(along * fx - across * fy, along * fy + across * fx, z0);
			a_out.halfLength = 0.5f * (hi - lo);
			a_out.halfWidth = 0.5f * (sideHi - sideLo);
			if (a_out.halfWidth > a_out.halfLength) {
				std::swap(a_out.halfWidth, a_out.halfLength);
				a_out.forwardX = -fy;
				a_out.forwardY = fx;
			}
			// Same downward-support projection used for actor contacts. On a flat face,
			// symmetric differences select a central representative instead of a random corner.
			constexpr float step = 0.001f;
			const auto downwardSupport = [&](float x, float y) {
				const float length = std::sqrt(x * x + y * y + 1.0f);
				const RE::hkVector4 direction{
					(frame.axes[0][0] * x + frame.axes[0][1] * y - frame.axes[0][2]) / length,
					(frame.axes[1][0] * x + frame.axes[1][1] * y - frame.axes[1][2]) / length,
					(frame.axes[2][0] * x + frame.axes[2][1] * y - frame.axes[2][2]) / length, 0.0f
				};
				return frame.shape->GetMaximumProjection(direction) * length;
			};
			const float supportX = (downwardSupport(step, 0.0f) - downwardSupport(-step, 0.0f)) / (2.0f * step);
			const float supportY = (downwardSupport(0.0f, step) - downwardSupport(0.0f, -step)) / (2.0f * step);
			a_out.centre = RE::NiPoint3((frame.origin[0] + supportX) * frame.scale, (frame.origin[1] + supportY) * frame.scale, z0);
			a_area = frame.shape->type == RE::hkpShapeType::kSphere ? SnowDeformationMath::CircleFootprint(a_out.halfLength) : SnowDeformationMath::BoxFootprint(a_out.halfLength, a_out.halfWidth);
		}
		return IsFinite(a_out.centre) && IsFinite(a_stampCentre) && std::isfinite(a_height) && a_height > 0.0f && a_height <= 256.0f &&
		       std::isfinite(a_area) && a_area > 0.0f && a_out.halfLength > 0.1f && a_out.halfLength <= 128.0f && a_out.halfWidth > 0.0f;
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
		desc.Format = DXGI_FORMAT_R32G32_FLOAT;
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
		activityDesc.Format = DXGI_FORMAT_R32_FLOAT;
		auto activitySrv = srvDesc;
		activitySrv.Format = activityDesc.Format;
		activityDesc.Width = kSlots;
		activityDesc.Height = kSlots;
		activityDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		for (uint32_t i = 0; i < kLevels; ++i) {
			auto& level = levels[i];
			level.cellSize = kCellSize * (i == 0 ? 1.0f : kCoarseScale);
			level.tileSize = level.cellSize * static_cast<float>(kTileTexels);
			level.fadeStart = kFadeStartTiles * level.tileSize;
			level.fadeEnd = kFadeEndTiles * level.tileSize;
			level.texture = eastl::make_unique<Texture2D>(desc, i == 0 ? "SnowDeformation::Field" : "SnowDeformation::FieldCoarse");
			level.texture->CreateSRV(srvDesc);
			level.texture->CreateUAV(uavDesc);
			level.activityTexture = eastl::make_unique<Texture2D>(activityDesc, i == 0 ? "SnowDeformation::Activity" : "SnowDeformation::ActivityCoarse");
			level.activityTexture->CreateSRV(activitySrv);
		}

		beforeTexture = eastl::make_unique<Texture2D>(desc, "SnowDeformation::FieldBefore");
		beforeTexture->CreateSRV(srvDesc);
		beforeTexture->CreateUAV(uavDesc);
	}

	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = kCoverageSize;
		desc.Height = kCoverageSize;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = desc.Format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srv.Texture2D.MipLevels = 1;
		for (size_t i = 0; i < coverageTextures.size(); ++i) {
			coverageTextures[i] = eastl::make_unique<Texture2D>(desc, i == 0 ? "SnowDeformation::Coverage0" : i == 1 ? "SnowDeformation::Coverage1" :
																													   "SnowDeformation::CoverageTopology");
			coverageTextures[i]->CreateSRV(srv);
		}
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
		blanketLandTexture = eastl::make_unique<Texture2D>(desc, "SnowDeformation::BlanketLand");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		blanketLandTexture->CreateSRV(srvDesc);

		desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		// The land survey keeps its original footprint. Each source cell supplies sixteen depth samples.
		desc.Width = desc.Height = kBlanketSampleScale * kBlanketTexels;
		blanketTexture = eastl::make_unique<Texture2D>(desc, "SnowDeformation::Blanket");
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
		desc.ByteWidth = sizeof(float) * 4 * kMaxStamps;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		probeBuffer = eastl::make_unique<Buffer>(desc, nullptr, "SnowDeformation::ProbeDepths");

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R32_FLOAT;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = 4 * kMaxStamps;
		probeBuffer->CreateUAV(uavDesc);

		desc.Usage = D3D11_USAGE_STAGING;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		probeReadback.Create(device, desc, "SnowDeformation::ProbeReadback%zu");
	}

	updateConstants = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<UpdateParams>(), "SnowDeformation::UpdateParams");
	drawConstants = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<SnowDeformation::DrawParams>(), "SnowDeformation::DrawParams");
	heightOverlayConstants = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<HeightOverlayParams>(), "SnowDeformation::HeightOverlayCB");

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
	EnsureShaders();
	heightOverlayCS.Get(L"Data\\Shaders\\SnowDeformation\\SnowDeformationHeightOverlayCS.hlsl", {}, "cs_5_0");
}

void SnowDeformation::ClearShaderCache()
{
	EndLandscapeDraw();
	snowShaders.Cancel();
	updateShaders.Cancel();
	for (auto& [key, entry] : decalShaders)
		entry.queue.Cancel();
	updateCS = nullptr;
	copyCS = nullptr;
	probeCS = nullptr;
	blanketCS = nullptr;
	heightOverlayCS.Reset();
	lightingHS = nullptr;
	lightingDS = nullptr;
	depthHS = nullptr;
	depthDS = nullptr;
	depthHSStock = nullptr;
	depthDSStock = nullptr;
	shaderCompileFailed = false;
	heightOverlayFailureLogged = false;
	lightingLayouts.clear();
	depthLayouts.clear();
	decalShaders.clear();
	lightingRejected.clear();
	lightingLayoutSeen = false;
}

bool SnowDeformation::EnsureShaders()
{
	if (shaderCompileFailed)
		return false;
	const bool vr = globals::game::isVR;
	const bool snowCoverLoaded = globals::features::snowCover.loaded;
	const bool skylightingLoaded = globals::features::skylighting.loaded;
	if (updateSnowCover != snowCoverLoaded || updateSkylighting != skylightingLoaded) {
		updateShaders.Cancel();
		updateCS = nullptr;
		blanketCS = nullptr;
		updateSnowCover = snowCoverLoaded;
		updateSkylighting = skylightingLoaded;
	}
	if (updateCS && copyCS && lightingHS && lightingDS && depthHS && depthDS && (!vr || (depthHSStock && depthDSStock)) && probeCS && blanketCS)
		return true;

	snowShaders.Update([this, vr](Util::AsyncShaderSet& a_set) {
		a_set.Add<ID3D11ComputeShader>(copyCS, L"Data\\Shaders\\SnowDeformation\\SnowDeformationCopyCS.hlsl", {});
		a_set.Add<ID3D11ComputeShader>(probeCS, L"Data\\Shaders\\SnowDeformation\\SnowDeformationProbeCS.hlsl", {});
		Util::AsyncShaderSet::Defines lightingDefines;
		if (vr)
			lightingDefines.emplace_back("VR", "");
		a_set.Add<ID3D11HullShader>(lightingHS, L"Data\\Shaders\\SnowDeformation\\SnowDeformationHS.hlsl", lightingDefines);
		a_set.Add<ID3D11DomainShader>(lightingDS, L"Data\\Shaders\\SnowDeformation\\SnowDeformationDS.hlsl", lightingDefines);
		Util::AsyncShaderSet::Defines depthDefines{ { "DEPTH_ONLY", "" } };
		if (vr)
			depthDefines.emplace_back("VR", "");
		a_set.Add<ID3D11HullShader>(depthHS, L"Data\\Shaders\\SnowDeformation\\SnowDeformationHS.hlsl", depthDefines);
		a_set.Add<ID3D11DomainShader>(depthDS, L"Data\\Shaders\\SnowDeformation\\SnowDeformationDS.hlsl", depthDefines);
		if (vr) {
			Util::AsyncShaderSet::Defines stockDefines = depthDefines;
			stockDefines.emplace_back("SD_STOCK_DEPTH", "");
			a_set.Add<ID3D11HullShader>(depthHSStock, L"Data\\Shaders\\SnowDeformation\\SnowDeformationHS.hlsl", stockDefines);
			a_set.Add<ID3D11DomainShader>(depthDSStock, L"Data\\Shaders\\SnowDeformation\\SnowDeformationDS.hlsl", stockDefines);
		}
	});
	updateShaders.Update([this](Util::AsyncShaderSet& a_set) {
		Util::AsyncShaderSet::Defines updateDefines;
		if (updateSkylighting)
			updateDefines.emplace_back("SKYLIGHTING", "");
		if (updateSnowCover)
			updateDefines.emplace_back("SNOW_COVER", "");
		a_set.Add<ID3D11ComputeShader>(updateCS, L"Data\\Shaders\\SnowDeformation\\SnowDeformationUpdateCS.hlsl", updateDefines);
		a_set.Add<ID3D11ComputeShader>(blanketCS, L"Data\\Shaders\\SnowDeformation\\SnowDeformationBlanketCS.hlsl", updateDefines);
	});

	const bool ready = updateCS && copyCS && lightingHS && lightingDS && depthHS && depthDS && (!vr || (depthHSStock && depthDSStock)) && probeCS && blanketCS;
	if (ready)
		return true;
	if (snowShaders.Pending() || updateShaders.Pending())
		return false;
	shaderCompileFailed = true;
	logger::error("[SnowDeformation] Shader compilation failed, prints are disabled until the shader cache is cleared");
	return false;
}

bool SnowDeformation::IsActiveContext() const
{
	if (!loaded || !settings.Enabled || !globals::shaderCache->IsEnabled())
		return false;
	auto player = globals::game::player;
	if (!player || !player->Is3DLoaded())
		return false;
	// No-sky worldspaces such as Blackreach still have exterior LAND cells.
	auto cell = player->GetParentCell();
	return cell && !cell->IsInteriorCell() && player->GetWorldspace();
}

bool SnowDeformation::IsSnowCoverActive() const
{
	const auto& snowCover = globals::features::snowCover;
	return settings.UseSnowCover && snowCover.loaded && snowCover.wsettings.EnableSnowCover && snowCover.views[6] && !Util::IsInterior();
}

bool SnowDeformation::MaySnowLie(const RE::NiPoint3& a_position, float a_reach) const
{
	return (CoverageMask(a_position.x - a_reach, a_position.y - a_reach, a_position.x + a_reach, a_position.y + a_reach) & 1u) != 0 ||
	       (IsSnowCoverActive() && globals::features::snowCover.MayCover(a_position, a_reach, a_reach));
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
	SnowTransport::clearRedistribution();
	blanketTextureValid = false;
	coverageDirty.store(true, std::memory_order_release);
	for (auto& level : levels)
		ClearLevel(level);
	windowValid = false;
	snapshotValid = false;
	lightingRejected.clear();
	probeReadback.Reset();
	std::scoped_lock lock(stampLock);
	measuredBlanket.clear();
	measuredSinks.clear();
	measuredDepth.clear();
	playerLayerProbe = {};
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
	if (!a_actor || a_stamps.size() >= kMaxStamps || a_actor->IsOnMount())
		return;

	auto root = a_actor->Get3D(false);
	auto tes = globals::game::tes;
	if (!root || !tes)
		return;

	const RE::NiPoint3 position = a_actor->GetPosition();
	const float reach = static_cast<float>(kWindowTiles) * kTileSize;
	if (std::abs(position.x - a_anchor.x) > reach || std::abs(position.y - a_anchor.y) > reach)
		return;

	float landZ = 0.0f;
	const bool hasRootLand = tes->GetLandHeight(position, landZ) && std::isfinite(landZ);
	if (!hasRootLand) {
		actorNoRootLand.fetch_add(1, std::memory_order_relaxed);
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

	if (auto equipped = a_actor->GetEquippedObject(true); equipped && equipped->GetFormType() == RE::FormType::Light && !a_actor->IsDead()) {
		Stamp torch{};
		torch.x = position.x;
		torch.y = position.y;
		torch.radius = kTorchRadius;
		torch.depth = kHeatMelt * kTorchScale;
		torch.rim = -std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight) * kHeatDepthScale;

		torch.landZ = landZ;
		torch.normalZ = LandNormalZ(tes, position, landZ);
		torch.kind = kKindMelt;
		a_stamps.push_back(torch);
		if (a_stamps.size() >= kMaxStamps)
			return;
	}

	const size_t firstStamp = a_stamps.size();
	const RE::FormID owner = a_actor->GetFormID();
	float applied = 0.0f;
	if (const auto sunk = actorSinks.find(owner); sunk != actorSinks.end() && sunk->second.applied)
		applied = sunk->second.sink;

	auto makeStamp = [&](const RE::NiPoint3& a_centre, float a_radius, float a_landZ, float a_motionX, float a_motionY, bool a_boot, float a_halfWidth = 0.0f, float a_forwardX = 1.0f, float a_forwardY = 0.0f) {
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

		stamp.normalZ = LandNormalZ(tes, a_centre, a_landZ);
		stamp.landZ = a_landZ;
		stamp.owner = owner;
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

		stamp.landZ = a_landZ;
		stamp.normalZ = LandNormalZ(tes, centre, a_landZ);
		stamp.owner = owner;
		stamp.kind = kKindWade;
		a_stamps.push_back(stamp);
	};

	contactScratch.clear();
	double bodyOffset = 0.0;
	uint32_t bodyCount = 0;
	const auto& actorCollisionShapes = ActorCollisions(a_actor, root);
	for (const auto& shape : actorCollisionShapes) {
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
	if (actorCollisionShapes.empty())
		actorNoShapes.fetch_add(1, std::memory_order_relaxed);
	if (SnowDeformationMath::ShouldEmitRootFallbackPrint(!actorCollisionShapes.empty(), !contactScratch.empty()) &&
		a_stamps.size() < kMaxStamps && a_stamps.size() - firstStamp < kMaxStampsPerActor) {
		const float clearance = position.z - landZ;
		const bool pressed = clearance <= kGroundClearance && clearance >= -kBelowGroundLimit;
		float motionX = 0.0f;
		float motionY = 0.0f;
		const auto previous = shapeMotion.find(a_actor);
		const bool wasPressed = previous != shapeMotion.end() && previous->second.frame + 1 == gatherFrame && previous->second.contact;
		TrackShapeMotion(a_actor, position, pressed, motionX, motionY);
		if (!wasPressed)
			motionX = motionY = 0.0f;
		if (pressed) {
			const float boundWidth = a_actor->GetBoundMax().x - a_actor->GetBoundMin().x;
			const float radius = std::clamp(boundWidth, kActorFallbackMinBoundWidth, kActorFallbackMaxBoundWidth) * kActorFallbackRadiusScale;
			makeStamp(position, radius, landZ, motionX, motionY, oriented);
		}
	}
	for (const auto& contact : contactScratch) {
		if (a_stamps.size() >= kMaxStamps || a_stamps.size() - firstStamp >= kMaxStampsPerActor)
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
		ActorFootprint footprint{};
		const auto projection = ProjectActorContact(tes, contact.object, lift, position.z + shapeReach, footprint);
		const bool pressed = projection == ContactProjection::Pressed;
		if (projection == ContactProjection::Unsupported) {
			actorUnsupportedShapes.fetch_add(1, std::memory_order_relaxed);
			// Do not synthesize a spherical print for unsupported collision shapes.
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
			makeStamp(footprint.centre, footprint.halfLength, footprint.landZ, motionX, motionY, booted && IsFootCollision(contact.object), footprint.halfWidth, footprint.forwardX, footprint.forwardY);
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
				actorWadeContacts.fetch_add(1, std::memory_order_relaxed);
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
		// Collision objects may attach after the actor 3D becomes available.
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
		actorShapes.clear();
		RestoreActorSinks();
		ClearMoverSlow();
		floatedObjects.clear();
		ownObjectDent.clear();
	}
	if (!gatherEnabled.load(std::memory_order_relaxed)) {
		shapeMotion.clear();
		actorShapes.clear();
		RestoreActorSinks();
		ClearMoverSlow();
		std::scoped_lock lock(stampLock);
		pendingStamps.clear();
		measuredSinks.clear();
		measuredDepth.clear();
		measuredBlanket.clear();
		floatedObjects.clear();
		ownObjectDent.clear();
		return;
	}

	++gatherFrame;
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
		if (auto* space = player->GetWorldspace())
			GatherMaterialCoverage(anchor, space->GetFormID(), Util::GetLandDataWorldspace(space)->GetFormID());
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
			if (gatherStamps.size() >= kMaxStamps)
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

	for (auto& stamp : gatherStamps)
		stamp.probeGatherFrame = gatherFrame.load(std::memory_order_relaxed);
	std::scoped_lock lock(stampLock);
	pendingStamps.swap(gatherStamps);
	objectSamples.swap(gatherObjectSamples);
}

RE::BSEventNotifyControl SnowDeformation::LandSink::ProcessEvent(const RE::TESCellFullyLoadedEvent*, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*)
{
	globals::features::snowDeformation.coverageDirty.store(true, std::memory_order_release);
	return RE::BSEventNotifyControl::kContinue;
}

namespace
{
	// Terrain quads draw with one index buffer between them and keep no CPU copy of it.
	const uint16_t* ReadLandIndices(const RE::BSGraphics::TriShape& a_mesh, size_t a_count, winrt::com_ptr<ID3D11Buffer>& a_buffer, std::vector<uint8_t>& a_bytes)
	{
		if (a_mesh.rawIndexData)
			return a_mesh.rawIndexData;
		auto* buffer = Util::AsReal(a_mesh.indexBuffer);
		if (!buffer)
			return nullptr;
		if (a_buffer.get() != buffer) {
			const Util::RendererLock lock(*globals::game::renderer);
			a_bytes = Util::ReadBuffer(globals::d3d::device, globals::d3d::context, buffer, "SnowDeformation::Terrain Indices Staging");
			a_buffer.copy_from(buffer);
			if (a_bytes.empty())
				logger::warn("[SnowDeformation] Could not read the terrain's index buffer, so its materials blend without its triangles");
		}
		return a_bytes.size() >= a_count * sizeof(uint16_t) ? reinterpret_cast<const uint16_t*>(a_bytes.data()) : nullptr;
	}

	LandscapeMaterialWeights::CellDiagonals ReadLandDiagonals(const RE::TESObjectLAND* a_land, uint32_t a_quad, int32_t a_quadX, int32_t a_quadY, winrt::com_ptr<ID3D11Buffer>& a_indexBuffer, std::vector<uint8_t>& a_indexBytes)
	{
		using namespace LandscapeMaterialWeights;
		CellDiagonals result{};
		auto* node = a_land->loadedData->mesh[a_quad];
		if (!node || node->GetChildren().empty())
			return result;
		auto* geometry = static_cast<RE::BSGeometry*>(node->GetChildren()[0].get());
		if (!geometry)
			return result;
		auto* shape = geometry->AsTriShape();
		const auto* mesh = geometry->GetGeometryRuntimeData().rendererData;
		if (!shape || !mesh || !mesh->rawVertexData)
			return result;
		const auto& data = shape->GetTrishapeRuntimeData();
		auto desc = mesh->vertexDesc;
		using Vertex = RE::BSGraphics::Vertex;
		const uint32_t stride = Util::VertexStrideFromDesc(std::bit_cast<uint64_t>(desc));
		const bool full = desc.HasFlag(Vertex::VF_FULLPREC) || (desc.HasFlag(Vertex::VF_UV) && desc.GetAttributeOffset(Vertex::VA_TEXCOORD0) >= 16);
		if (data.vertexCount != GridVertices || data.triangleCount != 512 || !desc.HasFlag(Vertex::VF_VERTEX) || stride < 3 * (full ? sizeof(float) : sizeof(uint16_t)))
			return result;
		const auto* rawIndices = ReadLandIndices(*mesh, data.triangleCount * size_t{ 3 }, a_indexBuffer, a_indexBytes);
		if (!rawIndices)
			return result;
		std::array<GridPoint, GridVertices> points{};
		std::array<bool, GridVertices> seen{};
		for (size_t i = 0; i < points.size(); ++i) {
			float xyz[3];
			if (full) {
				std::memcpy(xyz, mesh->rawVertexData + i * stride, sizeof(xyz));
			} else {
				uint16_t half[3];
				std::memcpy(half, mesh->rawVertexData + i * stride, sizeof(half));
				for (size_t component = 0; component < 3; ++component)
					xyz[component] = DirectX::PackedVector::XMConvertHalfToFloat(half[component]);
			}
			const auto position = geometry->world * RE::NiPoint3(xyz[0], xyz[1], xyz[2]);
			const float x = (position.x - static_cast<float>(a_quadX) * 2048.0f) / 128.0f;
			const float y = (position.y - static_cast<float>(a_quadY) * 2048.0f) / 128.0f;
			if (!std::isfinite(x) || !std::isfinite(y) || x < -0.01f || y < -0.01f || x > 16.01f || y > 16.01f)
				return {};
			const int ix = static_cast<int>(std::round(x)), iy = static_cast<int>(std::round(y));
			if (std::abs(x - ix) > 0.01f || std::abs(y - iy) > 0.01f || seen[iy * 17 + ix])
				return {};
			seen[iy * 17 + ix] = true;
			points[i] = { ix, iy };
		}
		CellDiagonals masks{};
		for (size_t i = 0; i < data.triangleCount; ++i) {
			const auto* indices = rawIndices + i * 3;
			if (indices[0] >= points.size() || indices[1] >= points.size() || indices[2] >= points.size() ||
				!AddTriangle(masks, { points[indices[0]], points[indices[1]], points[indices[2]] }))
				return {};
		}
		for (size_t i = 0; i < masks.size(); ++i) {
			result[i] = DecodeDiagonal(masks[i]);
			if (!result[i])
				return {};
		}
		return result;
	}
}

void SnowDeformation::GatherMaterialCoverage(const RE::NiPoint3& a_position, RE::FormID a_worldspace, RE::FormID a_landWorldspace)
{
	using namespace LandscapeMaterialWeights;
	const int32_t minX = FloorDiv(a_position.x, 2048.0f) - kCoverageQuads / 2;
	const int32_t minY = FloorDiv(a_position.y, 2048.0f) - kCoverageQuads / 2;
	const uint64_t seamRevision = LandscapeSeamsFix::GetInstance().GetMaterialRevision();
	const auto exterior = Util::GetExteriorGrid();
	if (!exterior) {
		gatheredMaterialMasks.fill(0);
		coverageDirty.store(true, std::memory_order_release);
		return;
	}
	if (!coverageDirty.exchange(false, std::memory_order_acq_rel) && gatheredSeamRevision == seamRevision && gatheredCoverageWorld == a_worldspace && gatheredCoverageX == minX && gatheredCoverageY == minY && gatheredGridX == exterior->originX && gatheredGridY == exterior->originY && gatheredGridWidth == exterior->width)
		return;
	CoverageSnapshot snapshot;
	gatheredMaterialMasks.fill(0);
	snapshot.worldspace = a_worldspace;
	snapshot.epoch = coverageEpoch.load(std::memory_order_acquire);
	snapshot.x = minX;
	snapshot.y = minY;
	for (auto& pixels : snapshot.pixels)
		pixels.resize(kCoverageSize * kCoverageSize);
	for (uint32_t y = 0; y < exterior->width; ++y) {
		for (uint32_t x = 0; x < exterior->width; ++x) {
			const int32_t cellX = exterior->originX + static_cast<int32_t>(x);
			const int32_t cellY = exterior->originY + static_cast<int32_t>(y);
			if (cellX * 2 + 1 < minX || cellY * 2 + 1 < minY || cellX * 2 >= minX + kCoverageQuads || cellY * 2 >= minY + kCoverageQuads)
				continue;
			const auto* land = Util::GetLoadedLand(*exterior, x, y);
			if (!land)
				continue;
			for (uint32_t quad = 0; quad < 4; ++quad) {
				const int32_t quadX = cellX * 2 + static_cast<int32_t>(quad & 1);
				const int32_t quadY = cellY * 2 + static_cast<int32_t>(quad >> 1);
				const int32_t pageX = quadX - minX, pageY = quadY - minY;
				if (pageX < 0 || pageY < 0 || pageX >= kCoverageQuads || pageY >= kCoverageQuads)
					continue;
				NativeGrid native{};
				std::array<RE::TESLandTexture*, EngineLayers> slots{};
				ReadNativeQuad(*land->loadedData, quad, RE::TESLandTexture::GetDefaultLandTexture(), slots, native);
				const auto healed = LandscapeSeamsFix::GetInstance().GetMaterialWeights({ a_landWorldspace, quadX, quadY });
				const auto diagonals = healed ? CellDiagonals{} : ReadLandDiagonals(land, quad, quadX, quadY, landIndexBuffer, landIndexBytes);
				for (size_t cy = 0; cy < 16; ++cy)
					for (size_t cx = 0; cx < 16; ++cx)
						snapshot.pixels[2][(pageY * GridSize + cy) * kCoverageSize + pageX * GridSize + cx][0] = diagonals[cy * 16 + cx];
				if (healed)
					++snapshot.healedQuads;
				else if (diagonals[0] != 0)
					++snapshot.triangleQuads;
				else
					++snapshot.fallbackQuads;
				std::array<uint8_t, MaterialCount> kinds{};
				for (size_t layer = 0; layer < EngineLayers; ++layer)
					kinds[layer] = ClassifyLandTexture(slots[layer]);
				for (size_t extra = EngineLayers; extra < MaterialCount; ++extra)
					kinds[extra] = healed ? ClassifyLandTexture(healed->extras[extra - EngineLayers]) : Rigid;
				for (size_t vertex = 0; vertex < GridVertices; ++vertex) {
					std::array<uint8_t, MaterialCount> weights{};
					for (size_t layer = 0; layer < MaterialCount; ++layer)
						weights[layer] = healed ? healed->weights[layer][vertex] : (layer < EngineLayers ? native[layer][vertex] : uint8_t{ 0 });
					const auto material = Aggregate(weights, kinds);
					const size_t pixel = (pageY * GridSize + vertex / GridSize) * kCoverageSize + pageX * GridSize + vertex % GridSize;
					for (size_t kind = 0; kind < MaterialCount; ++kind) {
						const auto value = static_cast<uint8_t>(std::round(material[kind] * 255.0f));
						snapshot.pixels[kind / 4][pixel][kind % 4] = value;
						if (value != 0)
							gatheredMaterialMasks[pageY * kCoverageQuads + pageX] |= static_cast<uint8_t>(1u << kind);
					}
				}
			}
		}
	}
	gatheredSeamRevision = seamRevision;
	gatheredCoverageWorld = a_worldspace;
	gatheredCoverageX = minX;
	gatheredCoverageY = minY;
	gatheredGridX = exterior->originX;
	gatheredGridY = exterior->originY;
	gatheredGridWidth = exterior->width;
	std::scoped_lock lock(stampLock);
	pendingCoverage = std::move(snapshot);
	coveragePending = true;
}

void SnowDeformation::UploadMaterialCoverage(RE::FormID a_worldspace)
{
	CoverageSnapshot snapshot;
	{
		std::scoped_lock lock(stampLock);
		if (coveragePending) {
			snapshot = std::move(pendingCoverage);
			coveragePending = false;
		}
	}
	const uint64_t epoch = coverageEpoch.load(std::memory_order_acquire);
	if (snapshot.worldspace == a_worldspace && snapshot.epoch == epoch && coverageTextures[0] && coverageTextures[1] && coverageTextures[2]) {
		for (size_t i = 0; i < coverageTextures.size(); ++i)
			globals::d3d::context->UpdateSubresource(coverageTextures[i]->resource.get(), 0, nullptr, snapshot.pixels[i].data(), kCoverageSize * 4, 0);
		coverageX = snapshot.x;
		coverageY = snapshot.y;
		uploadedCoverageWorld = a_worldspace;
		activeCoverage = std::move(snapshot);
		++fieldSerial;
	}
	if (uploadedCoverageWorld != a_worldspace || activeCoverage.epoch != epoch) {
		uploadedCoverageWorld = 0;
		activeCoverage = {};
		coverageDirty.store(true, std::memory_order_release);
	}
}

uint8_t SnowDeformation::CoverageMask(float a_lowX, float a_lowY, float a_highX, float a_highY) const
{
	if (uploadedCoverageWorld != windowWorldspace || activeCoverage.pixels[0].empty())
		return 0;
	const int32_t x0 = std::max(FloorDiv(a_lowX, 2048.0f), coverageX);
	const int32_t y0 = std::max(FloorDiv(a_lowY, 2048.0f), coverageY);
	const int32_t x1 = std::min(FloorDiv(a_highX, 2048.0f), coverageX + kCoverageQuads - 1);
	const int32_t y1 = std::min(FloorDiv(a_highY, 2048.0f), coverageY + kCoverageQuads - 1);
	uint8_t mask = 0;
	for (int32_t qy = y0; qy <= y1; ++qy) {
		for (int32_t qx = x0; qx <= x1; ++qx) {
			const int32_t vx0 = std::clamp(FloorDiv(a_lowX - qx * 2048.0f, 128.0f), 0, 16);
			const int32_t vy0 = std::clamp(FloorDiv(a_lowY - qy * 2048.0f, 128.0f), 0, 16);
			const int32_t vx1 = std::clamp(FloorDiv(a_highX - qx * 2048.0f, 128.0f) + 1, 0, 16);
			const int32_t vy1 = std::clamp(FloorDiv(a_highY - qy * 2048.0f, 128.0f) + 1, 0, 16);
			for (int32_t vy = vy0; vy <= vy1; ++vy) {
				for (int32_t vx = vx0; vx <= vx1; ++vx) {
					const size_t pixel = static_cast<size_t>((qy - coverageY) * 17 + vy) * kCoverageSize + (qx - coverageX) * 17 + vx;
					for (uint32_t kind = 0; kind < 8; ++kind)
						if (activeCoverage.pixels[kind / 4][pixel][kind % 4] != 0)
							mask |= static_cast<uint8_t>(1u << kind);
				}
			}
		}
	}
	return mask;
}

bool SnowDeformation::GatherTerrainMayRespond(float a_lowX, float a_lowY, float a_highX, float a_highY) const
{
	if (coverageDirty.load(std::memory_order_acquire))
		return true;
	auto player = globals::game::player;
	auto* space = player ? player->GetWorldspace() : nullptr;
	if (!space || space->GetFormID() != gatheredCoverageWorld)
		return true;
	uint8_t enabled = 1u;  // authored snow always responds
	for (size_t kind = 1; kind < 7; ++kind)
		if (settings.SoftGround && settings.SurfaceEnabled[kind] && settings.SurfaceDepth[kind] > 0.0f)
			enabled |= static_cast<uint8_t>(1u << kind);
	const int32_t x0 = FloorDiv(a_lowX, 2048.0f) - gatheredCoverageX;
	const int32_t y0 = FloorDiv(a_lowY, 2048.0f) - gatheredCoverageY;
	const int32_t x1 = FloorDiv(a_highX, 2048.0f) - gatheredCoverageX;
	const int32_t y1 = FloorDiv(a_highY, 2048.0f) - gatheredCoverageY;
	if (x0 < 0 || y0 < 0 || x1 >= kCoverageQuads || y1 >= kCoverageQuads)
		return true;
	for (int32_t y = y0; y <= y1; ++y)
		for (int32_t x = x0; x <= x1; ++x) {
			const auto mask = gatheredMaterialMasks[y * kCoverageQuads + x];
			if (mask == 0 || (mask & enabled) != 0)
				return true;
		}
	return false;
}

bool SnowDeformation::ProceduralSnowMayRespond(float a_lowX, float a_lowY, float a_highX, float a_highY) const
{
	// Do not reject unknown or out-of-window land. Bilinear blanket sampling
	// can use all four grid corners, so include the upper neighbour on each axis.
	if (!snapshotValid || !snapshotSnowBoundValid || blanketWorldspace != windowWorldspace || blanketLand.empty())
		return true;
	const int32_t x0 = FloorDiv(a_lowX, kBlanketCell);
	const int32_t y0 = FloorDiv(a_lowY, kBlanketCell);
	const int32_t x1 = FloorDiv(a_highX, kBlanketCell) + 1;
	const int32_t y1 = FloorDiv(a_highY, kBlanketCell) + 1;
	if (x0 < blanketMinX || y0 < blanketMinY || x1 >= blanketMinX + kBlanketTexels || y1 >= blanketMinY + kBlanketTexels)
		return true;
	for (int32_t y = y0; y <= y1; ++y)
		for (int32_t x = x0; x <= x1; ++x) {
			const size_t index = static_cast<size_t>(y & (kBlanketTexels - 1)) * kBlanketTexels + static_cast<size_t>(x & (kBlanketTexels - 1));
			const auto& land = blanketLand[index];
			if (blanketOwner[index][0] != x || blanketOwner[index][1] != y || land[1] < 0.0f || !std::isfinite(land[0]) || land[0] + snapshotSnowHeightOffset > 0.0f)
				return true;
		}
	return false;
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
		result.world = request.world;
		result.height = height;
		result.x = request.x;
		result.y = request.y;
		const RE::NiPoint3 centre(static_cast<float>(request.x) * kBlanketCell, static_cast<float>(request.y) * kBlanketCell, 0.0f);
		float landZ = request.landZ;
		bool landValid = !request.wantLand;
		if (request.wantLand) {
			result.hasLand = true;
			if (tes->GetLandHeight(centre, landZ) && std::isfinite(landZ)) {
				result.landZ = landZ;
				result.snow = 0.0f;
				landValid = true;
			}
		}
		if (request.wantCap && landValid) {
			result.hasCap = true;
			result.cap = height > 0.0f ? MeshCap(tes, centre.x, centre.y, landZ, height) : 1.0f;
			if (request.refine && result.cap < 1.0f) {
				result.capInfo = SnowMeshClearance::CheckRing([&](int dx, int dy) {
					const RE::NiPoint3 point(centre.x + dx * (kBlanketCell / 2), centre.y + dy * (kBlanketCell / 2), 0.0f);
					float z = 0.0f;
					return tes->GetLandHeight(point, z) && std::isfinite(z) &&
					       MeshCap(tes, point.x, point.y, z, kMaxBlanketHeight, true) == 1.0f;
				});
			}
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

uint8_t SnowDeformation::ApplySnowPhysics(const Contact& a_contact, float a_bottom, float a_landZ, float a_blanket, float a_depression, float a_actualDepression, RE::FormID a_ref)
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
	const float remaining = std::max(a_blanket - a_actualDepression, 0.0f);
	const float surface = a_landZ + remaining;
	bool changed = false;
	if (settings.SnowDrag) {
		const float submerged = SnowDeformationMath::SubmergedFraction(a_bottom, surface, a_contact.height);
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
	const float floorHeight = settings.DensityFloor && a_contact.exactSupport && a_blanket > 0.0f ? std::min(FloatRestHeight(a_contact, a_blanket, a_depression), remaining) : 0.0f;
	const float rest = a_landZ + floorHeight;
	if (settings.DensityFloor && a_contact.exactSupport && floorHeight > kFloorMinHeight && rest - a_bottom > kFloorTolerance) {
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
	if (!tes || !player || a_stamps.size() >= kMaxStamps)
		return;

	RefreshObjectRefs(tes, player);

	const float depth = std::clamp(settings.Depth, 1.0f, 20.0f);
	const float rim = depth * kRimHeight;
	const float carve = Util::IsInterior() ? 0.0f : std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	for (const auto& handle : objectRefs) {
		if (a_stamps.size() >= kMaxStamps)
			break;
		auto ref = handle.get();
		auto root = ref && ref->Is3DLoaded() ? ref->Get3D() : nullptr;
		if (!root)
			continue;

		const float weight = ref->GetWeight();
		CollectObjectContacts(root, weight);

		const float pressReach = std::max(kGroundClearance, carve);
		const RE::FormID refID = ref->GetFormID();
		const bool floated = floatedObjects.contains(refID);
		Contact support{};
		if (!SelectObjectSupport(tes, refID, carve, pressReach, support))
			continue;

		const float bottom = support.bottom;
		const RE::NiPoint3 probe = support.centre;
		const float landZ = support.landZ;
		const float impactScale = SnowDeformationMath::ImpactDepthScale(DownwardSpeed(support.object), kImpactReferenceSpeed, kMaxImpactScale);

		const bool floatCandidate = settings.DensityFloor && support.exactSupport && FloatRestHeight(support, carve, 0.0f) > kFloorMinHeight;
		const bool measureSnow = SnowDeformationMath::ProbesSnow(gatherOnUpdate, carve, settings.SnowDrag, floatCandidate);
		float blanket = 0.0f;
		float depression = 0.0f;
		float terrainDisplacement = 0.0f;
		bool noSnow = false;
		bool sampled = false;
		const float ownDent = [&]() {
			const auto it = ownObjectDent.find(refID);
			return it != ownObjectDent.end() ? it->second : 0.0f;
		}();
		float sampleOwnDent = ownDent;
		if (measureSnow) {
			std::scoped_lock lock(stampLock);
			const auto sample = measuredBlanket.find(refID);
			const uint64_t now = gatherFrame.load(std::memory_order_relaxed);
			// A readback belongs to the support at submission, not the current item position.
			sampled = sample != measuredBlanket.end() && sample->second.support == support.key &&
			          SnowDeformationMath::ObjectProbeMatches(sample->second.frame, now, kBlanketSampleFrames,
						  sample->second.x - probe.x, sample->second.y - probe.y, sample->second.landZ - landZ);
			blanket = SnowDeformationMath::MeasuredBlanket(sampled, sampled ? sample->second.frame : 0, now, kBlanketSampleFrames, sampled ? sample->second.raise : 0.0f, carve);
			if (blanket > 0.0f) {
				depression = std::clamp(sample->second.depression, 0.0f, blanket);
				sampleOwnDent = sample->second.ownDent;
				terrainDisplacement = sample->second.terrain;
			}
			noSnow = sampled && blanket <= 0.0f;
		}
		const float externalDepression = SnowDeformationMath::ExternalDepression(depression, sampleOwnDent);
		const bool physicsActive = blanket > 0.0f;
		const float floatingRest = floatCandidate ? std::min(FloatRestHeight(support, blanket, externalDepression), std::max(blanket - depression, 0.0f)) : 0.0f;
		const bool floating = physicsActive && floatCandidate && floatingRest > kFloorMinHeight;
		uint8_t physicsState = 0;
		if (SnowDeformationMath::RunsSnowPhysics(blanket, floated) && (settings.SnowDrag || settings.DensityFloor || floated))
			physicsState = ApplySnowPhysics(support, bottom, landZ + terrainDisplacement, blanket, externalDepression, depression, refID);

		if (measureSnow && a_stamps.size() < kMaxStamps) {
			const float normalZ = LandNormalZ(tes, probe, landZ);

			Stamp stamp{};
			stamp.x = support.centre.x;
			stamp.y = support.centre.y;
			stamp.radius = std::min(support.radius, kProbeMaxRadius);
			stamp.kind = kKindProbe;
			stamp.owner = refID;
			stamp.probeSupport = support.key;
			stamp.probeGatherFrame = gatherFrame.load(std::memory_order_relaxed);

			stamp.landZ = landZ;
			stamp.normalZ = normalZ;
			stamp.ownDent = ownDent;
			a_stamps.push_back(stamp);
		}
		// Do not let the first press excavate the support before the asynchronous
		// probe can establish a safe density floor. Preserve the existing own-dent
		// attribution while a replacement probe is pending.
		if (floatCandidate && measureSnow && !sampled)
			continue;
		float maxStampedDepth = 0.0f;
		for (const auto& contact : contactScratch) {
			if (a_stamps.size() >= kMaxStamps)
				break;
			const float area = contact.area > 0.0f ? contact.area : SnowDeformationMath::CircleFootprint(contact.radius);
			const float pressure = SnowDeformationMath::ContactPressure(contact.weight, area);
			const float weightScale = settings.WeightResponse ? SnowDeformationMath::WeightScale(pressure, kLightPressure, kHeavyPressure) : 1.0f;
			const float contactLandZ = contact.landZ;
			const float contactDrop = contact.clearance;
			if (gatherObjectSamples.size() < kMaxObjectSamples)
				gatherObjectSamples.push_back({ ref->GetDisplayFullName(), contact.weight, contact.radius, area, pressure, weightScale, contactDrop, physicsState, externalDepression, impactScale });

			const float pressFactor = SnowDeformationMath::ObjectPressFactor(contactDrop, pressReach) * impactScale;
			// A support-point readback is not evidence about a different contact.
			// Use the gather-owned material summary to retain authored/soft ground.
			const float reach = std::max(contact.radius, contact.halfWidth) * (1.0f + 2.0f * kRimWidth);
			const bool dryRigid = noSnow && contact.key == support.key &&
			                      !GatherTerrainMayRespond(contact.stampCentre.x - reach, contact.stampCentre.y - reach, contact.stampCentre.x + reach, contact.stampCentre.y + reach);
			if (!SnowDeformationMath::PressesSnow(dryRigid, weightScale, kMinWeightScale))
				continue;
			float stampDepth = depth * weightScale * pressFactor;
			float stampRim = rim * weightScale * pressFactor;
			const bool noCarve = floating;
			if (noCarve) {
				const float sinkCap = std::max(blanket - floatingRest, 0.0f);
				stampDepth = SnowDeformationMath::FloatingStampDepth(stampDepth, sinkCap, kChurn);
				if (stampDepth <= 0.0f)
					continue;
				stampRim = stampDepth * kRimHeight;
			}
			if (!noSnow)
				maxStampedDepth = std::max(maxStampedDepth, SnowDeformationMath::OwnStampDent(stampDepth, kChurn, noCarve ? 0.0f : (blanket > 0.0f ? blanket : carve)));
			Stamp stamp{};
			stamp.noCarve = noCarve;
			stamp.clearance = contactDrop;
			stamp.x = contact.stampCentre.x;
			stamp.y = contact.stampCentre.y;
			stamp.radius = contact.radius;
			stamp.halfWidth = contact.halfWidth;
			stamp.forwardX = contact.forwardX;
			stamp.forwardY = contact.forwardY;
			stamp.depth = stampDepth;
			stamp.rim = stampRim;
			TrackShapeMotion(contact.key, contact.stampCentre, false, stamp.motionX, stamp.motionY);

			stamp.landZ = contactLandZ;
			stamp.normalZ = LandNormalZ(tes, contact.centre, contactLandZ);
			a_stamps.push_back(stamp);
		}
		if (maxStampedDepth > 0.0f)
			ownObjectDent[refID] = maxStampedDepth;
		else
			ownObjectDent.erase(refID);
	}
}

void SnowDeformation::RefreshObjectRefs(RE::TES* a_tes, RE::Actor* a_player)
{
	if (objectScanFrame == 0 || gatherFrame - objectScanFrame >= kObjectScanFrames) {
		objectScanFrame = gatherFrame;
		const RE::NiPoint3 anchor = a_player->GetPosition();
		std::vector<std::pair<float, RE::ObjectRefHandle>> found;
		std::unordered_set<RE::FormID> inRange;
		a_tes->ForEachReferenceInRange(a_player, kObjectReach, [&](RE::TESObjectREFR* a_ref) {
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
		std::erase_if(ownObjectDent, [&](const auto& a_entry) { return !inRange.contains(a_entry.first); });
		objectRefs.clear();
		for (const auto& entry : found)
			objectRefs.push_back(entry.second);
	}
}

void SnowDeformation::CollectObjectContacts(RE::NiAVObject* a_root, float a_weight)
{
	contactScratch.clear();
	RE::bhkNiCollisionObject* anyCollision = nullptr;
	Util::TraverseCollision(a_root, [&](RE::bhkNiCollisionObject* a_object) -> RE::BSVisit::BSVisitControl {
		if (!anyCollision && a_object->body)
			anyCollision = a_object;
		ActorFootprint footprint{};
		RE::NiPoint3 stampCentre{};
		float height = 0.0f, area = 0.0f;
		if (ObjectShapeSupport(a_object, footprint, stampCentre, height, area)) {
			Contact contact{ a_object, footprint.centre, footprint.halfLength, a_object, a_weight, area };
			contact.stampCentre = stampCentre;
			contact.bottom = footprint.centre.z;
			contact.height = height;
			contact.halfWidth = footprint.halfWidth;
			contact.forwardX = footprint.forwardX;
			contact.forwardY = footprint.forwardY;
			contact.exactSupport = true;
			contactScratch.push_back(contact);
		} else {
			// Unknown shapes retain visual impressions and drag, but a bounding sphere
			// cannot safely determine an upward support force.
			RE::NiPoint3 centre;
			float radius = 0.0f;
			if (Util::GetShapeBound(a_object, centre, radius) && IsFinite(centre) && radius > 0.1f && radius <= 128.0f) {
				Contact contact{ a_object, centre, radius, a_object, a_weight, ShapeFootprintArea(a_object) };
				contact.stampCentre = centre;
				contact.bottom = centre.z - radius;
				contact.height = 2.0f * radius;
				contactScratch.push_back(contact);
			}
		}
		return RE::BSVisit::BSVisitControl::kContinue;
	});
	if (contactScratch.empty()) {
		const auto& bound = a_root->worldBound;
		if (!IsFinite(bound.center) || !(bound.radius > 0.1f) || bound.radius > 128.0f)
			return;
		Contact contact{ a_root, bound.center, bound.radius, anyCollision, a_weight, SnowDeformationMath::CircleFootprint(bound.radius) };
		contact.stampCentre = bound.center;
		contact.bottom = bound.center.z - bound.radius;
		contact.height = 2.0f * bound.radius;
		contactScratch.push_back(contact);
	}
}

bool SnowDeformation::SelectObjectSupport(RE::TES* a_tes, RE::FormID a_refID, float a_carve, float a_pressReach, Contact& a_support)
{
	float drop = 0.0f;
	bool haveObjectLand = false;
	size_t supportIndex = 0;
	for (size_t i = 0; i < contactScratch.size(); ++i) {
		auto& contact = contactScratch[i];
		float localLandZ = 0.0f;
		if (!a_tes->GetLandHeight(contact.centre, localLandZ) || !std::isfinite(localLandZ))
			continue;
		const float clearance = contact.bottom - localLandZ;
		contact.landZ = localLandZ;
		contact.clearance = clearance;
		contact.reachable = clearance >= -(a_carve + kBelowGroundLimit) && clearance <= a_pressReach;
		if (!contact.reachable)
			continue;
		if (!haveObjectLand || (contact.exactSupport && !contactScratch[supportIndex].exactSupport) ||
			(contact.exactSupport == contactScratch[supportIndex].exactSupport && clearance < drop)) {
			supportIndex = i;
			drop = clearance;
			haveObjectLand = true;
		}
	}
	if (!haveObjectLand) {
		floatedObjects.erase(a_refID);
		ownObjectDent.erase(a_refID);
		return false;
	}
	a_support = contactScratch[supportIndex];
	std::erase_if(contactScratch, [](const Contact& a_contact) { return !a_contact.reachable; });
	std::sort(contactScratch.begin(), contactScratch.end(), [](const Contact& a_lhs, const Contact& a_rhs) { return a_lhs.radius > a_rhs.radius; });
	if (contactScratch.size() > kMaxObjectShapes)
		contactScratch.resize(kMaxObjectShapes);
	return true;
}

uint8_t SnowDeformation::ClassifyLandTexture(RE::TESLandTexture* a_texture) const
{
	if (!a_texture)
		return 7;
	const auto fromMaterial = [](RE::MATERIAL_ID id) -> uint8_t {
		switch (id) {
		case RE::MATERIAL_ID::kSnow:
		case RE::MATERIAL_ID::kSnowStairs:
			return 0;
		case RE::MATERIAL_ID::kMud:
			return 1;
		case RE::MATERIAL_ID::kSand:
			return 2;
		case RE::MATERIAL_ID::kAsh:
			return 3;
		case RE::MATERIAL_ID::kDirt:
			return 4;
		case RE::MATERIAL_ID::kGrass:
			return 5;
		case RE::MATERIAL_ID::kGravel:
		case RE::MATERIAL_ID::kStoneBroken:
			return 6;
		case RE::MATERIAL_ID::kStone:
		case RE::MATERIAL_ID::kStoneHeavy:
		case RE::MATERIAL_ID::kStoneStairs:
		case RE::MATERIAL_ID::kIce:
		case RE::MATERIAL_ID::kIceForm:
			return 7;
		default:
			return 255;
		}
	};
	const auto material = a_texture->materialType ? fromMaterial(a_texture->materialType->materialID) : uint8_t{ 255 };
	if (material == 7)
		return 7;
	if (const auto found = settings.SurfaceFormOverrides.find(std::format("{:08X}", a_texture->GetFormID())); found != settings.SurfaceFormOverrides.end())
		return static_cast<uint8_t>(std::min(found->second, 7u));
	auto* textureSet = a_texture->textureSet ? Util::ResolveSeasonalSwap(a_texture->textureSet) : nullptr;
	const auto* diffuse = textureSet ? textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
	const auto path = Util::ToGameAssetPath(diffuse ? diffuse : "");
	if (const auto found = settings.SurfaceTextureOverrides.find(path); found != settings.SurfaceTextureOverrides.end())
		return static_cast<uint8_t>(std::min(found->second, 7u));
	if (material != 255)
		return material;
	const auto classify = [&path]() -> uint8_t {
		const auto leaf = path.substr(path.find_last_of("\\/") + 1);
		const auto has = [&leaf](std::string_view part) { return leaf.find(part) != std::string::npos; };
		if (has("ice"))
			return 7;
		if (has("snow"))
			return 0;
		if (leaf.starts_with("ash") || has("volcanicash") || has("ashland"))
			return 3;
		if (has("mud") || has("coastoceanfloor") || has("frozenmarshlichen"))
			return 1;
		if (has("sand") || has("coastbeach01") || has("coastbeach02"))
			return 2;
		if (has("gravel"))
			return 6;
		if (has("dirt") || has("forestfloor"))
			return 4;
		if (has("grass"))
			return 5;
		return 7;
	};
	return classify();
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
	if (!tes || !player || a_stamps.size() >= kMaxStamps)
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
			if (placed >= kMaxHandStamps || a_stamps.size() >= kMaxStamps)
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
		if (blob.count == 0 || placed >= kMaxHandStamps || a_stamps.size() >= kMaxStamps)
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
	if (!tes || !snowCover.loaded || !snowCover.fireMeltSettings.Enabled || a_stamps.size() >= kMaxStamps)
		return;

	const auto& fires = snowCover.perFrame.fireMelt;
	const float meltFloor = -std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight) * kHeatDepthScale;
	const uint32_t count = std::min<uint32_t>(fires.Count, static_cast<uint32_t>(std::size(fires.Spheres)));
	for (uint32_t i = 0; i < count && a_stamps.size() < kMaxStamps; ++i) {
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
	if (a_stamps.size() + 9 > kMaxStamps)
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
	for (size_t i = 0; i < pattern.count && a_stamps.size() < kMaxStamps; ++i) {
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
		stamp.snowOnly = a_event.element == kElementFire;
		stamp.landZ = groundZ;
		stamp.normalZ = LandNormalZ(tes, point, groundZ);
		a_stamps.push_back(stamp);
	}
}

bool SnowDeformation::IsSinkBlocked(RE::Actor* a_actor) const
{
	if (!settings.SinkActors || a_actor->IsDead() || a_actor->IsInRagdollState() || a_actor->IsOnMount())
		return true;
	if (auto state = a_actor->AsActorState(); state && state->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal)
		return true;
	auto controller = a_actor->GetCharController();
	if (!controller || controller->context.currentState != RE::hkpCharacterStateType::kOnGround)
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
	playerSlowCut.store(0.0f, std::memory_order_relaxed);
	playerBuried.store(0.0f, std::memory_order_relaxed);
	slowedMovers.store(0, std::memory_order_relaxed);
}

void SnowDeformation::UpdateMoverSlow(const std::vector<RE::ActorPtr>& a_actors)
{
	auto tes = globals::game::tes;
	const float blanket = std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	const bool active = gatherOnUpdate && tes && settings.SnowSlowsMovers && blanket > 0.0f && !Util::IsInterior();
	if (!active) {
		ClearMoverSlow();
		return;
	}

	++slowFrame;
	const float deltaTime = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, kMaxDeltaTime);
	const float response = 1.0f - std::exp(-deltaTime / kSlowResponse);

	for (const auto& actor : a_actors) {
		const RE::FormID id = actor->GetFormID();
		float cut = 0.0f;
		auto controller = actor->GetCharController();
		if (controller && !IsColdAdapted(actor.get()) && controller->context.currentState == RE::hkpCharacterStateType::kOnGround && !actor->IsDead() && !actor->IsInRagdollState() && !actor->IsOnMount()) {
			const RE::NiPoint3 position = actor->GetPosition();
			BlanketSample sample{};
			{
				std::scoped_lock lock(stampLock);
				const auto found = measuredBlanket.find(id);
				if (found != measuredBlanket.end() && SnowDeformationMath::HasFreshBlanket(true, found->second.frame, gatherFrame.load(std::memory_order_relaxed), kBlanketSampleFrames))
					sample = found->second;
			}
			const float immersion = sample.raise > 0.0f && std::hypot(sample.x - position.x, sample.y - position.y) <= 96.0 ?
			                            std::clamp(sample.landZ + sample.terrain + sample.raise - position.z, 0.0f, sample.raise) :
			                            0.0f;
			const float legHeight = std::max(kSlowLegFraction * (actor->GetBoundMax().z - actor->GetBoundMin().z), kSlowMinLeg);
			cut = SnowDeformationMath::WadeSlowdown(immersion, legHeight, settings.SnowSlowStrength);
			if (actor.get() == globals::game::player)
				playerBuried.store(immersion, std::memory_order_relaxed);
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

	// Recovery is driven by local receiving material coverage, including the interpolation halo.
	for (uint32_t i = 0; i < level.slots.size(); ++i) {
		auto& slot = level.slots[i];
		if (!slot.active)
			continue;
		slot.surfaceMask = CoverageMask(slot.tileX * level.tileSize - level.cellSize, slot.tileY * level.tileSize - level.cellSize, (slot.tileX + 1) * level.tileSize + level.cellSize, (slot.tileY + 1) * level.tileSize + level.cellSize);
		float slotDecay = 0.0f;
		for (size_t kind = 0; kind < surfaceResponse.size(); ++kind)
			if ((slot.surfaceMask & (1u << kind)) != 0)
				slotDecay = std::max(slotDecay, surfaceResponse[kind].w);
		slot.blanketBound *= blanketActive ? surfaceResponse[0].w : 0.0f;
		slot.terrainBound *= slotDecay;
		slot.bound = slot.blanketBound + slot.terrainBound;
		if (!inWindow(slot.tileX, slot.tileY, tileX, tileY) || slot.bound < kActiveEpsilon) {
			setEntry(i, kFlagClear);
			slot.active = false;
			slot.bound = 0.0f;
			slot.blanketBound = 0.0f;
			slot.terrainBound = 0.0f;
			level.activityDirty = true;
		} else {
			setEntry(i, 0);
			level.activityDirty = true;
		}
	}

	const bool seeding = coarse && coarse->windowValid && coarse->anyActive;
	// Bilinear coarse samples can cross a tile edge. Include every neighbouring
	// coarse tile that may contribute a height or material tag to this fine tile.
	const auto coarseSeed = [&](int32_t a_fineX, int32_t a_fineY) {
		Slot result{};
		if (!seeding)
			return result;
		const int32_t cx = FloorDiv(a_fineX, kCoarseScale);
		const int32_t cy = FloorDiv(a_fineY, kCoarseScale);
		for (int32_t dy = -1; dy <= 1; ++dy) {
			for (int32_t dx = -1; dx <= 1; ++dx) {
				const auto& slot = coarse->slots[slotIndex(cx + dx, cy + dy)];
				if (slot.active && slot.tileX == cx + dx && slot.tileY == cy + dy) {
					result.blanketBound = std::max(result.blanketBound, slot.blanketBound);
					result.terrainBound = std::max(result.terrainBound, slot.terrainBound);
					result.surfaceMask |= slot.surfaceMask;
				}
			}
		}
		return result;
	};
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
					const auto seed = coarseSeed(fx, fy);
					slot = { fx, fy, seed.blanketBound + seed.terrainBound, true, seed.surfaceMask, seed.blanketBound, seed.terrainBound };
					setEntry(index, kFlagFresh | kFlagSeed);
					level.activityDirty = true;
				}
			}
		}
	}

	UpdateParams updateParams{};
	const double originX = static_cast<double>(tileX) * level.tileSize;
	const double originY = static_cast<double>(tileY) * level.tileSize;
	const float carve = blanketActive ? blanketHeight : 0.0f;

	for (uint32_t i = 0; i < frameStampCount; ++i) {
		const auto& stamp = frameStamps[i];
		const uint8_t coverageMask = stampMasks[i];
		const float reach = stampReach[i];
		const float localX = static_cast<float>(stamp.x - originX);
		const float localY = static_cast<float>(stamp.y - originY);
		const float lowX = localX + std::min(0.0f, -stamp.motionX) - reach;
		const float lowY = localY + std::min(0.0f, -stamp.motionY) - reach;
		const float highX = localX + std::max(0.0f, -stamp.motionX) + reach;
		const float highY = localY + std::max(0.0f, -stamp.motionY) + reach;
		const bool wade = stamp.kind == kKindWade;
		const float stampCarve = wade ? std::max(carve - stamp.clearance, 0.0f) : (stamp.noCarve ? 0.0f : carve);
		float maxDepth = 1.0f, maxRim = 1.0f;
		for (const auto& response : surfaceResponse) {
			maxDepth = std::max(maxDepth, response.x);
			if (response.x > 0.0f)
				maxRim = std::max(maxRim, response.z);
		}
		const bool melt = stamp.kind == kKindMelt;
		const float possibleBlanketBound = melt ? std::max(-stamp.rim, 2.0f * kActiveEpsilon) :
		                                          std::max(stamp.depth * (1.0f + kChurn) + stampCarve, stamp.rim * (1.0f + kRimNoise));
		const float terrainBound = !wade && !melt ? std::max(stamp.depth * maxDepth * (1.0f + kChurn), stamp.rim * maxRim * (1.0f + kRimNoise)) : 0.0f;

		updateParams.Stamps[i] = { localX, localY, stamp.radius, stamp.depth };
		updateParams.StampShape[i] = { stamp.forwardX, stamp.forwardY, stamp.halfWidth, stamp.rim };
		updateParams.StampMotion[i] = { stamp.motionX, stamp.motionY, stamp.clearance, stamp.kind == kKindProbe || stamp.noCarve ? 0.0f : carve };
		updateParams.StampSurface[i] = { stamp.landZ, stamp.normalZ, stamp.kind == kKindMelt ? 1.0f : (stamp.snowOnly ? 2.0f : 0.0f), stamp.kind == kKindProbe ? -1.0f : (wade ? 1.0f + stamp.clearance : 0.0f) };
		updateParams.StampBounds[i] = { lowX, lowY, highX, highY };

		// Probes are read-only; they do not create or keep deformation tiles alive.
		if (stamp.kind == kKindProbe)
			continue;
		uint8_t stampMask = 0;
		for (size_t kind = 0; kind < 7; ++kind)
			if (surfaceResponse[kind].x > 0.0f && (coverageMask & (1u << kind)) != 0)
				stampMask |= static_cast<uint8_t>(1u << kind);

		const int32_t tx0 = std::max(FloorDiv(lowX, level.tileSize), -kWindowTiles);
		const int32_t tx1 = std::min(FloorDiv(highX, level.tileSize), kWindowTiles);
		const int32_t ty0 = std::max(FloorDiv(lowY, level.tileSize), -kWindowTiles);
		const int32_t ty1 = std::min(FloorDiv(highY, level.tileSize), kWindowTiles);
		for (int32_t ty = ty0; ty <= ty1; ++ty) {
			for (int32_t tx = tx0; tx <= tx1; ++tx) {
				const int32_t absoluteX = tileX + tx;
				const int32_t absoluteY = tileY + ty;
				const float tileLowX = absoluteX * level.tileSize - level.cellSize;
				const float tileLowY = absoluteY * level.tileSize - level.cellSize;
				const float tileHighX = (absoluteX + 1) * level.tileSize + level.cellSize;
				const float tileHighY = (absoluteY + 1) * level.tileSize + level.cellSize;
				const uint8_t tileMask = CoverageMask(tileLowX, tileLowY, tileHighX, tileHighY);
				const uint8_t receivingMask = stampMask & (tileMask != 0 ? tileMask : coverageMask);
				const bool snowPossible = (blanketActive && blanketHeight > 0.0f && ((tileMask != 0 ? tileMask : coverageMask) & 1u) != 0) ||
				                          (a_gateSnowCover && ProceduralSnowMayRespond(tileLowX, tileLowY, tileHighX, tileHighY));
				const float blanketBound = snowPossible ? possibleBlanketBound : 0.0f;
				if (blanketBound <= 0.0f && (receivingMask == 0 || terrainBound <= 0.0f))
					continue;
				const uint32_t index = slotIndex(absoluteX, absoluteY);
				auto& slot = level.slots[index];
				if (slot.active && slot.tileX == absoluteX && slot.tileY == absoluteY) {
					slot.blanketBound = std::max(slot.blanketBound, blanketBound);
					slot.terrainBound = std::max(slot.terrainBound, receivingMask != 0 ? terrainBound : 0.0f);
					slot.bound = slot.blanketBound + slot.terrainBound;
					slot.surfaceMask |= receivingMask;
					const int16_t existing = entryOfSlot[index];
					setEntry(index, existing >= 0 ? (entries[existing].packed >> 16) & (kFlagFresh | kFlagSeed) : 0);
				} else {
					const auto seed = coarseSeed(absoluteX, absoluteY);
					const float snowBound = std::max(blanketBound, seed.blanketBound);
					const float groundBound = std::max(receivingMask != 0 ? terrainBound : 0.0f, seed.terrainBound);
					if (snowBound + groundBound < kActiveEpsilon)
						continue;
					slot = { absoluteX, absoluteY, snowBound + groundBound, true, static_cast<uint8_t>(receivingMask | seed.surfaceMask), snowBound, groundBound };
					setEntry(index, seeding ? (kFlagFresh | kFlagSeed) : kFlagFresh);
				}
				level.activityDirty = true;
			}
		}
	}

	auto context = globals::d3d::context;
	const bool runBlanket = !fine && blanketActive && blanketCS;
	const bool runProbes = fine && (probeStampsPresent || (frameStampCount > 0 && (a_sinking || (settings.SnowSlowsMovers && blanketActive))));
	if (entryCount > 0 || runBlanket || runProbes) {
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
		const bool readBlanket = runBlanket || (blanketActive && blanketTextureValid);
		const auto& readCentre = runBlanket ? blanketCentre : blanketTextureCentre;
		updateParams.BlanketCell[0] = runBlanket ? blanketMinX : blanketTextureMinX;
		updateParams.BlanketCell[1] = runBlanket ? blanketMinY : blanketTextureMinY;
		updateParams.BlanketCell[2] = std::bit_cast<int32_t>(SnowTransport::bankTransitionBlend());
		updateParams.BlanketCell[3] = std::bit_cast<int32_t>(SnowTransport::bankShape());
		auto* redistribution = runBlanket ? SnowTransport::redistributionView(windowWorldspace) : nullptr;
		updateParams.BlanketShape = { blanketHeight, blanketModeChanged ? 1.0f : 0.0f, redistribution ? 1.f + SnowTransport::shoulderRounding() : 0.f, SnowTransport::bankRounding() };
		constexpr float blanketFadeScale = -1.0f / (kBlanketFadeEnd - kBlanketFadeStart);
		updateParams.BlanketFade = { static_cast<float>(static_cast<double>(readCentre.x) - originX), static_cast<float>(static_cast<double>(readCentre.y) - originY),
			blanketFadeScale, 1.0f - kBlanketFadeStart * blanketFadeScale };
		updateParams.Coarse = { static_cast<float>(originX - coarseOriginX), static_cast<float>(originY - coarseOriginY), coarse ? 1.0f / coarse->cellSize : 0.0f, a_deltaTime };
		updateParams.MaterialOrigin = { static_cast<float>(coverageX) * 2048.0f, static_cast<float>(coverageY) * 2048.0f, uploadedCoverageWorld == windowWorldspace ? 1.0f : 0.0f, readBlanket ? 1.0f : 0.0f };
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

		ID3D11ShaderResourceView* materialViews[3] = {};
		if (uploadedCoverageWorld == windowWorldspace)
			for (size_t i = 0; i < coverageTextures.size(); ++i)
				materialViews[i] = coverageTextures[i]->srv.get();
		context->CSSetShaderResources(7, 3, materialViews);
		if (runBlanket) {
			ID3D11ShaderResourceView* resources[5] = { nullptr, snowMap, probes, redistribution, blanketLandTexture->srv.get() };
			ID3D11UnorderedAccessView* uav = blanketTexture->uav.get();
			context->CSSetSamplers(0, 2, samplers);
			context->CSSetShaderResources(0, 5, resources);
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->CSSetShader(blanketCS.get(), nullptr, 0);
			context->Dispatch(kBlanketTexels / kBlanketSampleScale, kBlanketTexels / kBlanketSampleScale, 1);
			blanketTextureCentre = blanketCentre;
			blanketTextureMinX = blanketMinX;
			blanketTextureMinY = blanketMinY;
			blanketTextureValid = true;
			++blanketTextureGeneration;
			ID3D11ShaderResourceView* nullState = nullptr;
			context->CSSetShaderResources(3, 1, &nullState);
			ID3D11UnorderedAccessView* nullRaiseUAV = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &nullRaiseUAV, nullptr);
		}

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
			ID3D11ShaderResourceView* raise = readBlanket && blanketTexture ? blanketTexture->srv.get() : nullptr;
			ID3D11ShaderResourceView* resources[7] = { nullptr, snowMap, probes, tileList->SRV(), raise, beforeTexture->srv.get(), seeding ? coarse->texture->srv.get() : nullptr };
			ID3D11UnorderedAccessView* uav = level.texture->uav.get();
			context->CSSetShaderResources(0, 7, resources);
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->CSSetShader(updateCS.get(), nullptr, 0);
			context->Dispatch((kTileTexels / 8) * (kTileTexels / 8), entryCount, 1);
		}

		// Read the field and blanket that will actually be rendered this frame.
		if (runProbes)
			DispatchProbes(frameStampCount);

		ID3D11ShaderResourceView* nullResources[10] = {};
		ID3D11UnorderedAccessView* nullUAV = nullptr;
		ID3D11Buffer* nullBuffer = nullptr;
		context->CSSetShaderResources(0, 10, nullResources);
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
		SnowTransport::clearRedistribution();
		blanketTextureValid = false;
		playerLayerProbe = {};
		probeReadback.Reset();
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
		blanketWorldspace = 0;
		lightingRejected.clear();
		std::scoped_lock lock(stampLock);
		blanketRequests.clear();
		blanketResults.clear();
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

	UploadMaterialCoverage(worldspace);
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
	const bool useWeather = !Util::IsInterior();
	float snowfall = 0.0f;
	if (auto sky = globals::game::sky; useWeather && sky && sky->currentWeather) {
		const auto snows = [](const RE::TESWeather* a_weather) { return a_weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow); };
		const bool currentSnows = snows(sky->currentWeather);
		snowfall = SnowDeformationMath::BlendSnowfall(sky->lastWeather ? snows(sky->lastWeather) : currentSnows, currentSnows, sky->currentWeatherPct);
	}
	const float keepPerSecond = SnowDeformationMath::KeepPerSecond(std::clamp(settings.Lifetime, 10.0f, 1800.0f), kSnowfallRefill, snowfall);
	const float snowDecay = deltaTime > 0.0f ? std::pow(keepPerSecond, deltaTime) : 1.0f;
	float rainfall = 0.0f;
	if (auto sky = globals::game::sky; useWeather && sky && sky->currentWeather) {
		const auto rains = [](const RE::TESWeather* weather) { return weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy) ? 1.0f : 0.0f; };
		const float current = rains(sky->currentWeather);
		rainfall = sky->lastWeather ? std::lerp(rains(sky->lastWeather), current, std::clamp(sky->currentWeatherPct, 0.0f, 1.0f)) : current;
	}
	surfaceResponse[0] = { 1.0f, 1.0f, 1.0f, snowDecay };
	float decay = snowDecay;  // Conservative upper bound for tile retirement.
	for (size_t i = 1; i < surfaceResponse.size(); ++i) {
		const bool enabled = settings.SoftGround && i < 7 && settings.SurfaceEnabled[i] && settings.SurfaceDepth[i] > 0.0f;
		const float keep = SnowDeformationMath::GroundKeep(settings.Lifetime, settings.SurfaceLifetime[i], rainfall, i == 2, enabled, deltaTime);
		surfaceResponse[i] = { enabled ? settings.SurfaceDepth[i] * (i == 1 ? 1.0f + 0.5f * rainfall : 1.0f) : 0.0f, settings.SurfaceRadius[i], settings.SurfaceRim[i], keep };
		decay = std::max(decay, keep);
	}

	const bool snowCover = IsSnowCoverActive();
	probeOwners.clear();
	probeStampsPresent = false;
	stampMasks.clear();
	stampReach.clear();
	std::vector<std::pair<RE::FormID, float>> offSnow;
	uint32_t kept = 0;
	for (size_t s = 0; s < frameStamps.size() && kept < kMaxStamps; ++s) {
		auto stamp = frameStamps[s];
		if (stamp.kind == kKindWade && (!blanketActive || blanketHeight <= 0.0f))
			continue;
		float maxRadius = 1.0f;
		for (const auto& response : surfaceResponse)
			if (response.x > 0.0f)
				maxRadius = std::max(maxRadius, response.y);
		const float reach = std::max(stamp.radius, stamp.halfWidth) * maxRadius * (1.0f + 2.0f * kRimWidth) + 2.0f * kCellSize * kCoarseScale;
		const float x = static_cast<float>(stamp.x), y = static_cast<float>(stamp.y);
		const uint8_t mask = CoverageMask(x + std::min(0.0f, -stamp.motionX) - reach, y + std::min(0.0f, -stamp.motionY) - reach, x + std::max(0.0f, -stamp.motionX) + reach, y + std::max(0.0f, -stamp.motionY) + reach);
		bool terrainPossible = false;
		for (size_t kind = 0; kind < 7; ++kind)
			terrainPossible = terrainPossible || ((mask & (1u << kind)) != 0 && surfaceResponse[kind].x > 0.0f);
		const bool proceduralPossible = snowCover && ProceduralSnowMayRespond(x + std::min(0.0f, -stamp.motionX) - reach, y + std::min(0.0f, -stamp.motionY) - reach,
														 x + std::max(0.0f, -stamp.motionX) + reach, y + std::max(0.0f, -stamp.motionY) + reach);
		const bool snowPossible = mask != 0 && ((blanketActive && blanketHeight > 0.0f && (mask & 1u) != 0) || proceduralPossible);
		const float wade = stamp.kind == kKindWade ? blanketHeight - stamp.clearance : 0.0f;
		if (stamp.kind != kKindProbe && ((!terrainPossible && !snowPossible) || std::max({ stamp.depth, stamp.rim, wade }) < kActiveEpsilon)) {
			offSnow.emplace_back(stamp.owner, 0.0f);
			continue;
		}
		frameStamps[kept++] = stamp;
		probeStampsPresent = probeStampsPresent || stamp.kind == kKindProbe;
		stampMasks.push_back(mask);
		stampReach.push_back(reach);
		probeOwners.push_back(stamp.owner);
		if (stamp.kind == kKindWade)
			wadeEmitters.push_back({ static_cast<float>(stamp.x), static_cast<float>(stamp.y), stamp.landZ, stamp.clearance, stamp.radius, stamp.halfWidth,
				stamp.forwardX, stamp.forwardY, stamp.motionX, stamp.motionY, stamp.owner, stamp.trail });
	}
	frameStampCount = kept;
	debug.stamps = kept;

	const bool sinking = settings.SinkActors;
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
	if (SnowTransport::available() && uploadedCoverageWorld == worldspace && coverageTextures[0] && coverageTextures[1] && coverageTextures[2]) {
		const auto surfaceView = GetSurfaceView();
		SnowTransport::begin(worldspace, MaySnowLie(position, SnowTransport::kReach), coverageX * kCoverageQuadSize, coverageY * kCoverageQuadSize, surfaceView.blanketMinX, surfaceView.blanketMinY, surfaceView.blanket, surfaceView.field, blanketLandTexture ? blanketLandTexture->srv.get() : nullptr, coverageTextures[0]->srv.get(), coverageTextures[1]->srv.get(), coverageTextures[2]->srv.get(), fieldSampler.get());
	}
}

void SnowDeformation::UpdateBlanket(const RE::NiPoint3& a_position, RE::FormID a_worldspace)
{
	const float height = Util::IsInterior() ? 0.0f : std::clamp(settings.BlanketHeight, 0.0f, kMaxBlanketHeight);
	const bool wasActive = blanketActive;
	const float lastHeight = blanketHeight;
	if (lastHeight != height)
		SnowTransport::clearRedistribution();
	blanketModeChanged = (lastHeight > 0.0f) != (height > 0.0f);
	blanketActive = false;
	blanketHeight = height;

	auto tes = globals::game::tes;
	if ((height > 0.0f || IsSnowCoverActive()) && tes && blanketLandTexture && blanketTexture && blanketCS && !blanketLand.empty()) {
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
		std::vector<BlanketRequest> requests;
		{
			std::scoped_lock lock(stampLock);
			for (const auto& result : blanketResults) {
				const size_t index = static_cast<size_t>(result.y & (kBlanketTexels - 1)) * kBlanketTexels + static_cast<size_t>(result.x & (kBlanketTexels - 1));
				if (result.world != a_worldspace || blanketOwner[index][0] != result.x || blanketOwner[index][1] != result.y)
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
				if (result.hasCap && result.height == height) {
					land[2] = result.cap;
					land[3] = static_cast<float>(result.capInfo);
					blanketCapFrame[index] = frameIndex;
				}
				dirtyRows[index / kBlanketTexels] = true;
			}
			blanketResults.clear();
		}
		// Prioritize one nearby footprint per update. Use the regular cap budget
		// and keep all picks on the same thread as the original blanket rays.
		const bool refine = wasActive && height > 0.0f && SnowTransport::redistributionView(a_worldspace);
		constexpr int32_t radius = SnowMeshClearance::kRadius;
		const auto distanceSquared = [&](int32_t x, int32_t y) {
			const int32_t dx = x - (blanketMinX + kBlanketTexels / 2);
			const int32_t dy = y - (blanketMinY + kBlanketTexels / 2);
			return dx * dx + dy * dy;
		};
		int32_t nearest = radius * radius + 1;
		size_t candidate = blanketLand.size();
		blanketReady = 0;
		for (int32_t sy = 0; sy < kBlanketTexels; ++sy) {
			const int32_t wy = blanketMinY + ((sy - blanketMinY) & (kBlanketTexels - 1));
			for (int32_t sx = 0; sx < kBlanketTexels; ++sx) {
				const int32_t wx = blanketMinX + ((sx - blanketMinX) & (kBlanketTexels - 1));
				const size_t index = static_cast<size_t>(sy) * kBlanketTexels + sx;
				auto& owner = blanketOwner[index];
				auto& land = blanketLand[index];
				if (lastHeight != height) {
					land[3] = 0.0f;
					blanketCapFrame[index] = 0;
					dirtyRows[sy] = true;
				}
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
						requests.push_back({ wx, wy, 0.0f, true, height > 0.0f && wasActive && blanketCapFrame[index] == 0 });
					}
					continue;
				}
				capPending = capPending || blanketCapFrame[index] == 0;
				if (refine && land[2] < 1.0f && blanketCapFrame[index] &&
					SnowMeshClearance::NeedsCheck(static_cast<uint32_t>(land[3]), frameIndex - blanketCapFrame[index], kCapRefreshFrames)) {
					const int32_t distance = distanceSquared(wx, wy);
					if (distance < nearest) {
						nearest = distance;
						candidate = index;
					}
				}
				++blanketReady;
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

		if (wasActive && height > 0.0f) {
			constexpr uint32_t cells = kBlanketTexels * kBlanketTexels;
			uint32_t rays = 0;
			static_assert(kCapRaysPerFrame >= SnowMeshClearance::kProbeCost);
			if (candidate < blanketLand.size()) {
				const auto& owner = blanketOwner[candidate];
				requests.push_back({ owner[0], owner[1], blanketLand[candidate][0], false, true, true });
				blanketCapFrame[candidate] = frameIndex;
				rays += SnowMeshClearance::kProbeCost;
			}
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
					// Refresh nearby blockers and their ring together. A centre-only
					// refresh would briefly erase the previous clearance mask.
					if (refine && blanketLand[index][2] < 1.0f && distanceSquared(blanketOwner[index][0], blanketOwner[index][1]) <= radius * radius)
						continue;
					blanketCapFrame[index] = frameIndex;
					requests.push_back({ blanketOwner[index][0], blanketOwner[index][1], blanketLand[index][0], false, true });
					++rays;
					blanketCapCursor = (index + 1) % cells;
				}
			}
		}
		for (auto& request : requests)
			request.world = a_worldspace;
		{
			std::scoped_lock lock(stampLock);
			blanketRequests.swap(requests);
		}

		blanketActive = blanketReady > 0 && uploadedCoverageWorld == a_worldspace &&
		                (IsSnowCoverActive() || (height > 0.0f && std::ranges::any_of(activeCoverage.pixels[0], [](const auto& pixel) { return pixel[0] != 0; })));
	}

	if (!blanketActive)
		blanketTextureValid = false;
	if (blanketActive != wasActive || (blanketActive && blanketHeight != lastHeight))
		++fieldSerial;
}

SnowDeformation::SurfaceView SnowDeformation::GetSurfaceView() const
{
	SurfaceView view{};
	if (blanketActive && blanketTextureValid && blanketTexture) {
		view.blanket = blanketTexture->srv.get();
		view.blanketMinX = blanketTextureMinX;
		view.blanketMinY = blanketTextureMinY;
		view.blanketCentreX = blanketTextureCentre.x;
		view.blanketCentreY = blanketTextureCentre.y;
		view.blanketFadeScale = -1.0f / (kBlanketFadeEnd - kBlanketFadeStart);
		view.blanketFadeBias = 1.0f - kBlanketFadeStart * view.blanketFadeScale;
		view.blanketGeneration = blanketTextureGeneration;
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
	if (!blanketActive || blanketHeight <= 0.0f)
		return false;
	const float reach = kBlanketFadeEnd + kBlanketCell + std::max(a_bound.radius, 0.0f);
	return std::abs(a_bound.center.x - blanketCentre.x) < reach && std::abs(a_bound.center.y - blanketCentre.y) < reach;
}

void SnowDeformation::DispatchProbes(uint32_t a_stampCount)
{
	auto* slot = probeReadback.Acquire();
	if (!probeCS || !probeBuffer || !slot || a_stampCount == 0)
		return;

	CS_GPU_PASS("SnowDeformation::Probe");
	auto context = globals::d3d::context;
	ID3D11UnorderedAccessView* uav = probeBuffer->uav.get();
	ID3D11ShaderResourceView* field = levels[0].texture->srv.get();
	ID3D11SamplerState* sampler = fieldSampler.get();
	ID3D11ShaderResourceView* blanket = blanketActive && blanketTextureValid && blanketTexture ? blanketTexture->srv.get() : nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShaderResources(0, 1, &field);
	context->CSSetShaderResources(4, 1, &blanket);
	ID3D11ShaderResourceView* coarse = levels[1].windowValid ? levels[1].texture->srv.get() : nullptr;
	context->CSSetShaderResources(6, 1, &coarse);
	context->CSSetSamplers(0, 1, &sampler);
	context->CSSetShader(probeCS.get(), nullptr, 0);
	context->Dispatch((a_stampCount + 63) / 64, 1, 1);
	ID3D11ShaderResourceView* nullBlanket = nullptr;
	context->CSSetShaderResources(4, 1, &nullBlanket);
	ID3D11UnorderedAccessView* nullProbeUAV = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &nullProbeUAV, nullptr);
	context->CopyResource(slot->resources[0].get(), probeBuffer->resource.get());

	auto& frame = slot->meta;
	frame.owners.assign(probeOwners.begin(), probeOwners.begin() + a_stampCount);
	frame.stamps.assign(frameStamps.begin(), frameStamps.begin() + a_stampCount);
	probeReadback.Submit(*slot, globals::state->frameCount);
}

void SnowDeformation::ReadProbes()
{
	auto context = globals::d3d::context;
	std::vector<std::pair<RE::FormID, float>> measurements;
	std::vector<std::pair<RE::FormID, float>> frameMeasurements;
	std::vector<std::pair<RE::FormID, BlanketSample>> frameBlankets;
	const auto readProbe = [&](const auto& slot, auto mapped) {
		const auto& frame = slot.meta;

		frameMeasurements.clear();
		frameBlankets.clear();
		const auto* depths = static_cast<const float*>(mapped[0].pData);
		for (size_t i = 0; i < frame.owners.size(); ++i) {
			if (frame.owners[i] == 0)
				continue;
			const float depth = std::isfinite(depths[i]) ? std::clamp(depths[i], 0.0f, kMaxSink) : 0.0f;
			const auto& stamp = frame.stamps[i];
			const uint64_t gatherNow = gatherFrame.load(std::memory_order_relaxed);
			if (!SnowDeformationMath::HasFreshBlanket(true, stamp.probeGatherFrame, gatherNow, kBlanketSampleFrames))
				continue;
			if (stamp.kind == kKindProbe) {
				if (depths[3 * kMaxStamps + i] != 1.0f)
					continue;  // Missing coverage is not a dry support measurement.
				const float raise = std::isfinite(depths[kMaxStamps + i]) ? std::clamp(depths[kMaxStamps + i], 0.0f, kMaxBlanketHeight) : 0.0f;
				std::scoped_lock lock(stampLock);
				auto& sample = measuredBlanket[stamp.owner];
				if (stamp.probeGatherFrame >= sample.frame)
					sample = { raise, stamp.probeGatherFrame, stamp.probeSupport, stamp.x, stamp.y, stamp.landZ, depth, stamp.ownDent, std::isfinite(depths[2 * kMaxStamps + i]) ? depths[2 * kMaxStamps + i] : 0.0f };
				continue;
			}
			if (stamp.kind == kKindPress) {
				auto found = std::find_if(frameMeasurements.begin(), frameMeasurements.end(), [&](const auto& a_entry) { return a_entry.first == frame.owners[i]; });
				if (found == frameMeasurements.end())
					frameMeasurements.emplace_back(frame.owners[i], depth);
				else
					found->second = std::max(found->second, depth);
			}

			const float raise = std::isfinite(depths[kMaxStamps + i]) ? std::clamp(depths[kMaxStamps + i], 0.0f, kMaxBlanketHeight) : 0.0f;
			const float terrain = std::isfinite(depths[2 * kMaxStamps + i]) ? depths[2 * kMaxStamps + i] : 0.0f;
			if (auto* player = globals::game::player; player && stamp.owner == player->GetFormID() && stamp.kind == kKindPress && stamp.probeGatherFrame >= playerLayerProbe.frame) {
				const float fullRaise = std::isfinite(depths[3 * kMaxStamps + i]) ? std::clamp(depths[3 * kMaxStamps + i], 0.0f, kMaxBlanketHeight) : 0.0f;
				playerLayerProbe = { stamp.probeGatherFrame, fullRaise, raise, terrain, depth };
			}
			const BlanketSample sample{ raise, stamp.probeGatherFrame, nullptr, stamp.x, stamp.y, stamp.landZ, 0.0f, 0.0f, terrain };
			auto foundRaise = std::find_if(frameBlankets.begin(), frameBlankets.end(), [&](const auto& a_entry) { return a_entry.first == frame.owners[i]; });
			if (foundRaise == frameBlankets.end())
				frameBlankets.emplace_back(frame.owners[i], sample);
			else if (sample.raise > 0.0f && (foundRaise->second.raise <= 0.0f || sample.raise + sample.terrain > foundRaise->second.raise + foundRaise->second.terrain))
				foundRaise->second = sample;
		}

		for (const auto& entry : frameMeasurements) {
			auto found = std::find_if(measurements.begin(), measurements.end(), [&](const auto& a_entry) { return a_entry.first == entry.first; });
			if (found == measurements.end())
				measurements.push_back(entry);
			else
				found->second = entry.second;
		}
		{
			std::scoped_lock lock(stampLock);
			for (const auto& [owner, sample] : frameBlankets) {
				auto& stored = measuredBlanket[owner];
				if (sample.frame >= stored.frame)
					stored = sample;
			}
		}
	};
	probeReadback.Poll(context, readProbe, { .stopAtBusy = true });
	PublishMeasurements(measurements);
	{
		std::scoped_lock lock(stampLock);
		const uint64_t now = gatherFrame.load(std::memory_order_relaxed);
		std::erase_if(measuredBlanket, [now](const auto& a_entry) { return now > a_entry.second.frame + kBlanketSampleForgetFrames; });
	}
}

void SnowDeformation::PublishMeasurements(const std::vector<std::pair<RE::FormID, float>>& a_measurements)
{
	if (a_measurements.empty())
		return;
	std::scoped_lock lock(stampLock);
	for (const auto& [owner, depth] : a_measurements) {
		measuredSinks[owner] = depth;
		measuredDepth[owner] = depth;
	}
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
			// Display pixels: upscaling must not make the prints coarser or fade them out closer.
			const auto& perfMode = globals::features::upscaling.perfMode;
			const float displayHeight = (perfMode.IsHookActive() ? perfMode.GetDisplayScreenSize() : globals::state->screenSize).y;
			mainPixelScale = static_cast<float>(std::sqrt(m(1, 0) * m(1, 0) + m(1, 1) * m(1, 1) + m(1, 2) * m(1, 2))) * 0.5f * displayHeight;
		} else if (!sameView(mainCamera, key)) {
			return false;
		}
	}

	if (boundCamera.valid && boundCamera.serial == key.serial && boundCamera.clamped == key.clamped && boundCamera.shadow == key.shadow && sameView(boundCamera, key))
		return true;

	const auto& fine = levels[0];
	const double originX = static_cast<double>(fine.windowTileX) * fine.tileSize;
	const double originY = static_cast<double>(fine.windowTileY) * fine.tileSize;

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
		a_block.windowOffset = { static_cast<float>(static_cast<double>(a_posAdjust.x) - originX), static_cast<float>(static_cast<double>(a_posAdjust.y) - originY), 0.0f, 0.0f };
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
	const float spacingScale = a_kind == DrawKind::Shadow ? 2.0f : 1.0f;
	PopulateFieldDrawParams(params, spacingScale, a_clamped);
	drawConstants->Update(params);

	boundCamera = key;
	return true;
}

void SnowDeformation::PopulateFieldDrawParams(DrawParams& o_params, float a_spacingScale, bool a_clamped) const
{
	STATIC_ASSERT_ALIGNAS_16(DrawParams);
	static_assert(sizeof(DrawParams) == 28 * 16);
	const auto& fine = levels[0];
	const auto& coarse = levels[1];
	const double originX = static_cast<double>(fine.windowTileX) * fine.tileSize;
	const double originY = static_cast<double>(fine.windowTileY) * fine.tileSize;
	const double coarseOriginX = static_cast<double>(coarse.windowTileX) * coarse.tileSize;
	const double coarseOriginY = static_cast<double>(coarse.windowTileY) * coarse.tileSize;
	const float maxBound = std::max(fine.maxBound, coarse.maxBound);
	const bool blanket = blanketActive && blanketTextureValid;
	const double blanketPeriod = static_cast<double>(kBlanketTexels);
	const double blanketOffsetX = std::fmod(originX / kBlanketCell, blanketPeriod);
	const double blanketOffsetY = std::fmod(originY / kBlanketCell, blanketPeriod);

	o_params.WindowOffset.z = fine.tileSize;
	o_params.WindowOffset.w = 1.0f / fine.tileSize;
	o_params.FieldParams = { 1.0f / fine.cellSize, static_cast<float>((static_cast<uint32_t>(fine.windowTileX) & (kSlots - 1)) * kTileTexels),
		static_cast<float>((static_cast<uint32_t>(fine.windowTileY) & (kSlots - 1)) * kTileTexels), 1.0f / static_cast<float>(kTexels) };
	o_params.FadeParams = { fine.tileSize * 0.5f, fine.fadeStart, 1.0f / (fine.fadeEnd - fine.fadeStart), 2.0f * fine.cellSize };
	o_params.TessParams = { kMaxTessellation, 1.0f / (kMinSpacing * a_spacingScale), 1.0f / kDetailDistance, kMinNormalZ };
	o_params.MaterialOrigin = { static_cast<float>(originX - static_cast<double>(coverageX) * 2048.0), static_cast<float>(originY - static_cast<double>(coverageY) * 2048.0), uploadedCoverageWorld == windowWorldspace ? 1.0f : 0.0f, 0.0f };
	o_params.DetailParams.x = mainPixelScale;
	o_params.DetailParams.y = 1.0f / (std::clamp(settings.TrianglePixels, 2.0f, 32.0f) * a_spacingScale);
	o_params.DetailParams.z = 1.0f / kAmplitudePixels;
	o_params.RangeParams = { maxBound, maxBound + (blanket ? kMaxBlanketHeight : 0.0f), a_clamped ? 1.0f : 0.0f, 1.0f / kBoundDepth };
	o_params.BlanketParams = { static_cast<float>(blanketOffsetX < 0.0 ? blanketOffsetX + blanketPeriod : blanketOffsetX),
		static_cast<float>(blanketOffsetY < 0.0 ? blanketOffsetY + blanketPeriod : blanketOffsetY), blanket ? 1.0f : 0.0f, 1.0f / kBlanketSpacing };
	o_params.BlanketWindow = { static_cast<float>(static_cast<double>(blanketTextureMinX) * kBlanketCell - originX), static_cast<float>(static_cast<double>(blanketTextureMinY) * kBlanketCell - originY), blanket && blanketHeight <= 0.0f ? 1.0f : 0.0f, 0.0f };
	constexpr float blanketFadeScale = -1.0f / (kBlanketFadeEnd - kBlanketFadeStart);
	o_params.BlanketFade = blanket ? PackedFloat4{ static_cast<float>(static_cast<double>(blanketTextureCentre.x) - originX), static_cast<float>(static_cast<double>(blanketTextureCentre.y) - originY), blanketFadeScale, 1.0f - kBlanketFadeStart * blanketFadeScale } : PackedFloat4{};
	o_params.SlotParams[0] = static_cast<int32_t>(static_cast<uint32_t>(fine.windowTileX) & (kSlots - 1));
	o_params.SlotParams[1] = static_cast<int32_t>(static_cast<uint32_t>(fine.windowTileY) & (kSlots - 1));
	o_params.SlotParams[2] = kWindowTiles;
	o_params.SlotParams[3] = static_cast<int32_t>(kSlots - 1);
	o_params.WindowOffset1 = { static_cast<float>(originX - coarseOriginX), static_cast<float>(originY - coarseOriginY), coarse.tileSize, 1.0f / coarse.tileSize };
	o_params.FieldParams1 = { 1.0f / coarse.cellSize, static_cast<float>((static_cast<uint32_t>(coarse.windowTileX) & (kSlots - 1)) * kTileTexels),
		static_cast<float>((static_cast<uint32_t>(coarse.windowTileY) & (kSlots - 1)) * kTileTexels), 2.0f * coarse.cellSize };
	o_params.FadeParams1 = { coarse.tileSize * 0.5f, coarse.fadeStart, 1.0f / (coarse.fadeEnd - coarse.fadeStart), coarse.windowValid ? 1.0f : 0.0f };
	o_params.SlotParams1[0] = static_cast<int32_t>(static_cast<uint32_t>(coarse.windowTileX) & (kSlots - 1));
	o_params.SlotParams1[1] = static_cast<int32_t>(static_cast<uint32_t>(coarse.windowTileY) & (kSlots - 1));
	o_params.SlotParams1[2] = kWindowTiles;
	o_params.SlotParams1[3] = static_cast<int32_t>(kSlots - 1);
}

bool SnowDeformation::HasHeightFieldOverlay() const noexcept
{
	return loaded && settings.Enabled && !shaderCompileFailed && windowValid &&
	       levels[0].windowValid && levels[0].texture && (blanketActive || levels[0].maxBound > 0.0f || levels[1].maxBound > 0.0f);
}

void SnowDeformation::ApplyHeightFieldOverlay(const HeightFieldOverlayContext& a_context)
{
	if (!HasHeightFieldOverlay() || !a_context.context || !a_context.baseHeightSRV ||
		!a_context.terrainHeightSRV || !a_context.heightUAV || a_context.dimension == 0 ||
		!EnsureShaders() || !heightOverlayConstants || !drawConstants || !fieldSampler)
		return;
	// Compiled here so a missing overlay shader only skips the lift, never the prints.
	auto* overlayCS = heightOverlayCS.Get(L"Data\\Shaders\\SnowDeformation\\SnowDeformationHeightOverlayCS.hlsl", {}, "cs_5_0");
	if (!overlayCS) {
		if (heightOverlayCS.Pending())
			return;
		if (!heightOverlayFailureLogged) {
			heightOverlayFailureLogged = true;
			logger::error("[SnowDeformation] Height field overlay shader failed to compile; the terrain height overlay is skipped");
		}
		return;
	}

	CS_GPU_PASS("SnowDeformation::HeightFieldOverlay");
	const auto& fine = levels[0];
	const double originX = static_cast<double>(fine.windowTileX) * fine.tileSize;
	const double originY = static_cast<double>(fine.windowTileY) * fine.tileSize;

	DrawParams params{};
	PopulateFieldDrawParams(params, 1.0f, false);
	drawConstants->Update(params);
	boundCamera.valid = false;

	HeightOverlayParams overlayParams{};
	overlayParams.OverlayCenter = float2{ a_context.centerX, a_context.centerY };
	overlayParams.OverlayHalfExtent = a_context.halfExtent;
	overlayParams.OverlayTexelSize = a_context.texelSize;
	overlayParams.FineOrigin = float2{ static_cast<float>(originX), static_cast<float>(originY) };
	overlayParams.OverlayDimension = a_context.dimension;
	overlayParams.MissingHeight = a_context.missingHeight;
	heightOverlayConstants->Update(overlayParams);

	auto* ctx = a_context.context;
	ID3D11Buffer* cbs[]{ drawConstants->CB(), heightOverlayConstants->CB() };
	ID3D11ShaderResourceView* srvs[]{
		levels[0].texture->srv.get(),
		nullptr,
		blanketActive && blanketTexture ? blanketTexture->srv.get() : nullptr,
		levels[1].windowValid && levels[1].texture ? levels[1].texture->srv.get() : nullptr,
		nullptr,
		coverageTextures[0]->srv.get(),
		coverageTextures[1]->srv.get(),
		coverageTextures[2]->srv.get(),
		a_context.baseHeightSRV,
		a_context.terrainHeightSRV
	};
	ID3D11SamplerState* sampler = fieldSampler.get();
	ID3D11UnorderedAccessView* uav = a_context.heightUAV;
	ctx->CSSetConstantBuffers(0, 2, cbs);
	ctx->CSSetShaderResources(0, static_cast<UINT>(std::size(srvs)), srvs);
	ctx->CSSetSamplers(0, 1, &sampler);
	ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	ctx->CSSetShader(overlayCS, nullptr, 0);
	const uint32_t groups = (a_context.dimension + 7U) / 8U;
	ctx->Dispatch(groups, groups, 1U);

	ID3D11ShaderResourceView* nullSRVs[std::size(srvs)]{};
	ID3D11UnorderedAccessView* nullUAV{};
	ID3D11SamplerState* nullSampler{};
	ID3D11Buffer* nullCBs[2]{};
	ctx->CSSetShader(nullptr, nullptr, 0);
	ctx->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	ctx->CSSetShaderResources(0, static_cast<UINT>(std::size(nullSRVs)), nullSRVs);
	ctx->CSSetSamplers(0, 1, &nullSampler);
	ctx->CSSetConstantBuffers(0, 2, nullCBs);
}

void SnowDeformation::BeginLandscapeDraw(RE::BSRenderPass* a_pass, DrawKind a_kind)
{
	if (drawActive)
		EndLandscapeDraw();
	// Terrain page bakes replay landscape passes and must stay undisplaced.
	if (shaderCompileFailed || !windowValid || globals::features::extendedMaterials.terrainVTBake.IsBaking())
		return;

	const bool learnLayout = a_kind == DrawKind::Lighting && !lightingLayoutSeen;
	const bool displacing = levels[0].anyActive || levels[1].anyActive || (blanketActive && blanketHeight > 0.0f);
	if (!displacing && !learnLayout)
		return;

	auto state = globals::state;
	if (state->isMapMenuOpen || !lightingHS || !depthHS || !lightingDS || !depthDS ||
		(globals::game::isVR && (!depthHSStock || !depthDSStock)))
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
	if (!a_pass || !a_pass->geometry)
		return false;
	auto* geometry = a_pass->geometry;
	auto property = a_pass->shaderProperty;
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	if (!property || !property->flags.any(Flag::kDecal, Flag::kDynamicDecal) || IsReflectionPass())
		return false;

	bool registered = false;
	{
		std::scoped_lock lock(decalLock);
		registered = decalGeometries.contains(geometry);
	}

	// Dynamic Bloodpool Framework uses skinned decal meshes rather than registered
	// landscape geometry decals. Identify both pool layers by their mesh node names.
	// Compatibility approach inspired by DTD commit 33e4f724 (ApocryphaRealm).
	const auto* poolRoot = registered ? nullptr : geometry->parent;
	if (!registered) {
		const auto* shapeName = geometry->name.c_str();
		const auto* rootName = poolRoot ? poolRoot->name.c_str() : nullptr;
		if (!shapeName || !rootName || std::string_view(rootName) != "DynamicDecal")
			return false;
		const std::string_view shape(shapeName);
		if (!shape.starts_with("Decal:") && !shape.starts_with("DecalExt:"))
			return false;
	}

	const auto& bound = geometry->worldBound;
	if (!(OverlapsActivity(bound) || InBlanketRange(bound)))
		return false;

	if (poolRoot) {
		// Only route pools close to native landscape height. Do not move the
		// scene graph or retain pool pointers beyond the current draw.
		constexpr float kLandTolerance = 6.0f;
		const auto& position = poolRoot->world.translate;
		auto tes = globals::game::tes;
		float landZ = 0.0f;
		if (!tes || !IsFinite(position) || !tes->GetLandHeight(position, landZ) ||
			!std::isfinite(landZ) || std::abs(position.z - landZ) > kLandTolerance)
			return false;
	}

	ID3D11VertexShader* vertexShader = nullptr;
	globals::d3d::context->VSGetShader(&vertexShader, nullptr, nullptr);
	if (vertexShader)
		vertexShader->Release();
	bool decalPending = false;
	const DecalShaders* shaders = vertexShader ? DecalShadersFor(vertexShader, decalPending) : nullptr;
	if (!shaders) {
		if (!decalPending)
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

const SnowDeformation::DecalShaders* SnowDeformation::DecalShadersFor(ID3D11VertexShader* a_bound, bool& a_pending)
{
	a_pending = false;
	const RE::BSGraphics::VertexShader* source = nullptr;
	auto vanilla = *globals::game::currentVertexShader;
	if (vanilla && reinterpret_cast<ID3D11VertexShader*>(vanilla->shader) == a_bound) {
		source = vanilla;
	} else if (auto state = globals::state; state->currentShader) {
		auto replacement = globals::shaderCache->GetVertexShader(*state->currentShader, state->modifiedVertexDescriptor);
		if (replacement && reinterpret_cast<ID3D11VertexShader*>(replacement->shader) == a_bound)
			source = replacement;
	}
	if (!source || source->byteCodeSize < 20)
		return nullptr;

	uint64_t checksum[2] = {};
	std::memcpy(checksum, source->rawBytecode + 4, sizeof(checksum));
	const uint64_t key = checksum[0] ^ (checksum[1] * 0x9E3779B97F4A7C15ull);
	auto [it, inserted] = decalShaders.try_emplace(key);
	auto& entry = it->second;
	if (inserted) {
		std::vector<ParsedElement> elements;
		std::string layout, outLayout, fields, world, worldPosition;
		bool hasDistances = false;
		if (!ParseLayout(source->rawBytecode, source->byteCodeSize, elements) || !GenerateDecalLayout(elements, layout, outLayout, fields, world, worldPosition, hasDistances) || (globals::game::isVR && worldPosition.empty())) {
			entry.failed = true;
			logger::info("[SnowDeformation] Decal vertex shader {:X} has no usable output layout; its decals stay undisplaced", source->id);
			return nullptr;
		}
		if (world.empty())
			world = " ";
		entry.defineStorage = { { "SD_LAYOUT", layout }, { "SD_OUT_LAYOUT", outLayout }, { "SD_FIELDS", fields }, { "SD_WORLD", world } };
		if (!worldPosition.empty())
			entry.defineStorage.emplace_back("SD_WORLD_POSITION", worldPosition);
		if (hasDistances)
			entry.defineStorage.emplace_back("SD_CLIPCULL", "1");
		if (globals::game::isVR)
			entry.defineStorage.emplace_back("VR", "");
		entry.defines.reserve(entry.defineStorage.size());
		for (const auto& [name, value] : entry.defineStorage)
			entry.defines.emplace_back(name.c_str(), value.c_str());
	}
	if (entry.failed)
		return nullptr;
	if (entry.hs && entry.ds)
		return &entry;
	auto& defines = entry.defines;
	entry.queue.Update([&](Util::AsyncShaderSet& a_set) {
		a_set.Add<ID3D11HullShader>(entry.hs, L"Data\\Shaders\\SnowDeformation\\SnowDeformationHS.hlsl", defines, "main");
		a_set.Add<ID3D11DomainShader>(entry.ds, L"Data\\Shaders\\SnowDeformation\\SnowDeformationDecalDS.hlsl", defines, "main");
	});
	if (entry.hs && entry.ds)
		return &entry;
	if (entry.queue.Pending()) {
		a_pending = true;
		return nullptr;
	}
	entry.failed = true;
	entry.hs = nullptr;
	entry.ds = nullptr;
	logger::error("[SnowDeformation] Decal displacement shaders failed to compile for vertex shader {:X}", source->id);
	return nullptr;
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
	if (activeKind == DrawKind::Depth)
		prepassRouted.insert(activeGeometry);

	if (globals::game::isVR && activeKind != DrawKind::Lighting && activeKind != DrawKind::Decal) {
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
	ID3D11ShaderResourceView* hullResources[8] = { nullptr, levels[0].activityTexture->srv.get(), blanket, nullptr, levels[1].activityTexture->srv.get(), coverageTextures[0]->srv.get(), coverageTextures[1]->srv.get(), coverageTextures[2]->srv.get() };
	ID3D11ShaderResourceView* domainResources[8] = { levels[0].texture->srv.get(), levels[0].activityTexture->srv.get(), blanket, levels[1].texture->srv.get(), levels[1].activityTexture->srv.get(), coverageTextures[0]->srv.get(), coverageTextures[1]->srv.get(), coverageTextures[2]->srv.get() };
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
	context->HSSetShaderResources(0, 8, hullResources);
	context->HSSetSamplers(0, 1, &sampler);
	context->DSSetConstantBuffers(0, 1, &constants);
	context->DSSetShaderResources(0, 8, domainResources);
	context->DSSetSamplers(0, 1, &sampler);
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
	activeGeometry = nullptr;
	activeHS = nullptr;
	activeDS = nullptr;
	if (!stagesBound)
		return;
	stagesBound = false;

	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* nullViews[8] = {};
	ID3D11Buffer* nullBuffers[1] = {};
	ID3D11SamplerState* nullSampler = nullptr;
	context->HSSetShader(nullptr, nullptr, 0);
	context->DSSetShader(nullptr, nullptr, 0);
	context->HSSetShaderResources(0, 8, nullViews);
	context->DSSetShaderResources(0, 8, nullViews);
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
	UpdateField();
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
	const auto& snow = globals::features::snowCover;
	// Snow map is normalized; use its maximum possible contribution for either
	// sign of mapZscale. Do not use a centre height or slope as an upper bound.
	snapshotSnowHeightOffset = -snow.settings.SnowHeightOffset + 0.5f * std::abs(snow.wsettings.mapZscale) + snow.perFrame.SeasonalAltitude;
	if (snow.perFrame.TimeSnowing > 0.0f)
		snapshotSnowHeightOffset += snow.wsettings.FreshSnowReach;
	snapshotSnowBoundValid = std::isfinite(snapshotSnowHeightOffset) && std::isfinite(snow.perFrame.TimeSnowing);
	snapshotEye = Util::GetEyePosition(0);
}

void SnowDeformation::GameLoaded()
{
	coverageEpoch.fetch_add(1, std::memory_order_acq_rel);
	coverageDirty.store(true, std::memory_order_release);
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
	singleton.BeginLandscapeDraw(Pass, singleton.inZPrepass ? DrawKind::Depth : DrawKind::Shadow);
}

void SnowDeformation::Hooks::BSUtilityShader_RestoreGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::snowDeformation.EndLandscapeDraw();
	func(This, Pass, RenderFlags);
}

void SnowDeformation::Hooks::Main_RenderDepth::thunk(bool a1, bool a2)
{
	auto& singleton = globals::features::snowDeformation;
	singleton.EndLandscapeDraw();
	singleton.prepassRouted.clear();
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

bool SnowDeformation::Hooks::TESObjectLAND_SetupMaterial::thunk(RE::TESObjectLAND* a_land)
{
	const bool result = func(a_land);
	if (result)
		globals::features::snowDeformation.coverageDirty.store(true, std::memory_order_release);
	return result;
}

void SnowDeformation::Hooks::Install()
{
	stl::detour_thunk<TESObjectLAND_SetupMaterial>(REL::RelocationID(18368, 18791));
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
	logger::debug("[SnowDeformation] Installed hooks");
}

void SnowDeformation::PostPostLoad()
{
	Hooks::Install();
}

void SnowDeformation::DataLoaded()
{
	if (auto source = RE::ScriptEventSourceHolder::GetSingleton()) {
		source->AddEventSink<RE::TESSpellCastEvent>(&spellCastSink);
		source->AddEventSink<RE::TESEquipEvent>(&equipSink);
		source->AddEventSink<RE::TESCellFullyLoadedEvent>(&landSink);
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
		const char* names[] = { nullptr,
			T(TKEY("surface_mud"), "Mud"), T(TKEY("surface_sand"), "Sand"),
			T(TKEY("surface_ash"), "Ash"), T(TKEY("surface_dirt"), "Dirt"),
			T(TKEY("surface_grass"), "Grass"), T(TKEY("surface_gravel"), "Gravel") };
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

	ImGui::Checkbox(T(TKEY("sink_actors"), "Sink Into Prints"), &settings.SinkActors);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("sink_actors_tooltip"), "Lowers characters only where the final displaced surface is below the original collision terrain, including fully compressed snow blankets."));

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
	ImGui::Text("%s: %u / %u", T(TKEY("debug_actor_contacts"), "Actor shape diagnostics (cumulative: projected / wade)"), actorProjectedContacts.load(std::memory_order_relaxed), actorWadeContacts.load(std::memory_order_relaxed));
	ImGui::Text("%s: %u / %u / %u", T(TKEY("debug_actor_unavailable"), "Actor unavailable (unsupported shapes / no shapes / no root land)"), actorUnsupportedShapes.load(std::memory_order_relaxed), actorNoShapes.load(std::memory_order_relaxed), actorNoRootLand.load(std::memory_order_relaxed));
	if (ImGui::TreeNode(T(TKEY("debug_material_coverage"), "Landscape material coverage"))) {
		ImGui::Text("%s: %u / %u / %u", T(TKEY("debug_coverage_topology"), "Quads (triangles / healed / fallback)"), activeCoverage.triangleQuads, activeCoverage.healedQuads, activeCoverage.fallbackQuads);
		const char* materialNames[] = { T(TKEY("debug_material_snow"), "Snow"), T(TKEY("surface_mud"), "Mud"), T(TKEY("surface_sand"), "Sand"), T(TKEY("surface_ash"), "Ash"), T(TKEY("surface_dirt"), "Dirt"), T(TKEY("surface_grass"), "Grass"), T(TKEY("surface_gravel"), "Gravel"), T(TKEY("debug_material_rigid"), "Rigid") };
		static int selectedMaterial = 0;
		ImGui::Combo(T(TKEY("debug_material_layer"), "Material"), &selectedMaterial, materialNames, 8);
		if (auto* player = globals::game::player; player && uploadedCoverageWorld == windowWorldspace && !activeCoverage.pixels[0].empty()) {
			const auto position = player->GetPosition();
			const int32_t qx = FloorDiv(position.x, 2048.0f) - coverageX;
			const int32_t qy = FloorDiv(position.y, 2048.0f) - coverageY;
			if (qx >= 0 && qx < kCoverageQuads && qy >= 0 && qy < kCoverageQuads) {
				const float size = std::max(1.0f, std::min(255.0f, ImGui::GetContentRegionAvail().x) / 17.0f);
				const ImVec2 origin = ImGui::GetCursorScreenPos();
				auto* draw = ImGui::GetWindowDrawList();
				for (int y = 0; y < 17; ++y) {
					for (int x = 0; x < 17; ++x) {
						const size_t pixel = static_cast<size_t>(qy * 17 + y) * kCoverageSize + qx * 17 + x;
						const auto weight = activeCoverage.pixels[selectedMaterial / 4][pixel][selectedMaterial % 4];
						const ImVec2 lo(origin.x + x * size, origin.y + (16 - y) * size);
						draw->AddRectFilled(lo, ImVec2(lo.x + size, lo.y + size), IM_COL32(weight, weight, weight, 255));
					}
				}
				ImGui::Dummy(ImVec2(17 * size, 17 * size));
				ImGui::TextUnformatted(T(TKEY("debug_coverage_legend"), "Current landscape quad: black = 0%, white = 100% (native vertices)."));
			}
		}
		if (SnowDeformationMath::HasFreshBlanket(playerLayerProbe.frame != 0, playerLayerProbe.frame, gatherFrame.load(std::memory_order_relaxed), kBlanketSampleFrames)) {
			ImGui::Text("%s: %.2f / %.2f / %.2f / %.2f", T(TKEY("debug_layer_probe"), "Player contact (blanket height / snow offset / terrain offset / sink)"), playerLayerProbe.height, playerLayerProbe.remaining - playerLayerProbe.height, playerLayerProbe.terrain, playerLayerProbe.sink);
		} else {
			ImGui::TextUnformatted(T(TKEY("debug_layer_probe_unavailable"), "No fresh player contact measurement."));
		}
		ImGui::TreePop();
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
		{ "ActorProjectedContacts", actorProjectedContacts.load(std::memory_order_relaxed) },
		{ "ActorWadeContacts", actorWadeContacts.load(std::memory_order_relaxed) },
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
	coverageDirty.store(true, std::memory_order_release);
	settings = o_json;
	// Normalize config keys exactly as the lookup normalizes diffuse paths. If aliases
	// collide, an already canonical key wins; otherwise sorted input gives a stable winner.
	std::vector<std::pair<std::string, uint32_t>> textureOverrides(settings.SurfaceTextureOverrides.begin(), settings.SurfaceTextureOverrides.end());
	std::sort(textureOverrides.begin(), textureOverrides.end());
	settings.SurfaceTextureOverrides.clear();
	for (const auto& [path, kind] : textureOverrides) {
		const auto normalized = Util::ToGameAssetPath(path);
		if (path == normalized)
			settings.SurfaceTextureOverrides.insert_or_assign(normalized, kind);
		else
			settings.SurfaceTextureOverrides.try_emplace(normalized, kind);
	}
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
	coverageDirty.store(true, std::memory_order_release);
	settings = {};
}

#undef I18N_KEY_PREFIX
