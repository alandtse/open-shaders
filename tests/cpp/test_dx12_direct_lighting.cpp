#include "Features/DX12/CharacterTopologyPolicy.h"
#include "Features/DX12/DirectLightingPolicy.h"
#include "Features/DX12/GlowingSurfacePolicy.h"
#include "Features/DX12/IlluminationCapture.h"
#include "Features/DX12/IlluminationCoverage.h"
#include "Features/DX12/IlluminationMaterialPolicy.h"
#include "Features/DX12/IlluminationMip.h"
#include "Features/LightLimitFix/RadiusMath.h"
#include "Common/RaytracedIllumination.hlsli"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using Catch::Approx;
using namespace DX12Native;

namespace
{
	auto ReadDDS(const DirectX::Blob& dds)
	{
		return [&dds](size_t offset, std::span<uint8_t> bytes) {
			if (offset > dds.GetBufferSize() || bytes.size() > dds.GetBufferSize() - offset)
				return false;
			std::memcpy(bytes.data(), static_cast<const uint8_t*>(dds.GetBufferPointer()) + offset, bytes.size());
			return true;
		};
	}

	HitLight Lamp(float reach = 512.0f)
	{
		HitLight lamp{};
		lamp.positionRadius.w = reach;
		lamp.colorClearance = { 2.0f, 1.0f, 0.5f, 0.0f };
		return lamp;
	}
}

TEST_CASE("Direct lighting settings survive old and damaged profiles", "[dx12][direct]")
{
	using DX12::IlluminationSettings;
	using nlohmann::json;
	CHECK(json::object().get<IlluminationSettings>().direct == DX12::DirectLightingSettings{});
	IlluminationSettings values;
	values.direct = { .enabled = false, .allLampsCastShadows = false, .shadows = false, .mode = DX12::ReconstructionMode::Off, .sizeByReach = false, .contactShadows = false, .colouredShadows = false, .glowLamps = false, .samples = 4.0f, .lampSize = 3.0f, .contactLength = 2.0f, .microShadows = 0.25f, .glowStrength = 2.0f, .sunSoftness = 1.0f, .fixtureClearance = 12.0f };
	CHECK(json(values).get<IlluminationSettings>() == values);

	const json damaged{ { "direct", { { "enabled", "yes" }, { "samples", 900 }, { "lampSize", -4 }, { "sunSoftness", nullptr } } } };
	const auto direct = damaged.get<IlluminationSettings>().direct;
	CHECK(direct.enabled);
	CHECK(direct.samples == float(kDirectMaxSamples));
	CHECK(direct.lampSize == 0.0f);
	CHECK(direct.sunSoftness == DX12::DirectLightingSettings{}.sunSoftness);
	CHECK(json{ { "direct", 3 } }.get<IlluminationSettings>().direct == DX12::DirectLightingSettings{});
}

TEST_CASE("Vanilla occlusion yields only to a delivered replacement", "[dx12][direct]")
{
	DX12::IlluminationSettings settings;
	settings.aoStrength = 1.0f;
	settings.occlusion = DX12::AmbientOcclusion::RayTraced;
	CHECK_FALSE(settings.ReplacesVanillaAO(false, true, true));
	CHECK_FALSE(settings.ReplacesVanillaAO(true, false, true));
	CHECK_FALSE(settings.ReplacesVanillaAO(true, true, false));
	CHECK(settings.ReplacesVanillaAO(true, true, true));

	settings.direct.enabled = settings.enableGI = settings.enableReflections = false;
	settings.occlusion = DX12::AmbientOcclusion::ScreenSpace;
	CHECK(settings.NeedsPrimaryDepth());
	CHECK_FALSE(settings.NeedsMaterials());
	CHECK(DX12::IlluminationPlan(settings).active == 0);
	CHECK(settings.ReplacesVanillaAO(true, true, false));
	CHECK_FALSE(settings.ReplacesVanillaAO(false, true, false));
	CHECK_FALSE(settings.ReplacesVanillaAO(true, false, false));
	settings.aoStrength = 0.0f;
	CHECK_FALSE(settings.NeedsPrimaryDepth());
	CHECK_FALSE(settings.ReplacesVanillaAO(true, true, true));
	settings.aoStrength = 1.0f;
	settings.occlusion = DX12::AmbientOcclusion::Off;
	CHECK_FALSE(settings.NeedsPrimaryDepth());
	CHECK_FALSE(settings.ReplacesVanillaAO(true, true, true));
}

TEST_CASE("Material resolution is independent of ray density and reconstruction", "[dx12][direct]")
{
	DX12::IlluminationSettings settings;
	settings.enableReflections = settings.enableGI = settings.direct.shadows = false;
	for (uint32_t view = 0; view <= settings.kLastMaterialView; ++view) {
		const auto flags = kHitSignals | kMaterialControl | kCoverageControl | (view << kMaterialViewShift);
		CHECK((flags >> kMaterialViewShift) == view);
		CHECK(((view << kMaterialViewShift) & kHitSignals) == 0);
	}
	settings.occlusion = DX12::AmbientOcclusion::Off;
	CHECK(settings.NeedsMaterials());
	CHECK(DX12::IlluminationPlan(settings).active == 0);
	settings.direct.enabled = false;
	CHECK_FALSE(settings.NeedsMaterials());
	CHECK_FALSE(settings.NeedsPrimaryDepth());
	settings.materialView = kViewHeight;
	CHECK(settings.NeedsMaterials());
	settings.materialView = kViewPrimaryMatch;
	CHECK_FALSE(settings.NeedsMaterials());
	CHECK(settings.NeedsPrimaryDepth());
	CHECK(nlohmann::json(settings).get<DX12::IlluminationSettings>() == settings);
	settings.materialView++;
	CHECK(nlohmann::json(settings).get<DX12::IlluminationSettings>().materialView == 0);
	settings.materialView = 0;
	settings.enableGI = true;
	settings.giMode = DX12::ReconstructionMode::Off;
	CHECK(settings.NeedsMaterials());
	settings.giMode = DX12::ReconstructionMode::Performance;
	CHECK(settings.NeedsMaterials());
}

TEST_CASE("Character visibility and shadow casting select independent ray masks", "[dx12][direct]")
{
	using DX12::IlluminationSettings;
	using nlohmann::json;
	const IlluminationSettings defaults;
	CHECK(defaults.direct.CharacterMask() == kMovingGeometry);
	const auto legacy = json{ { "direct", { { "characterReceivers", nullptr }, { "characterCasters", "off" } } } }.get<IlluminationSettings>();
	CHECK(legacy.direct.CharacterMask() == kMovingGeometry);

	auto settings = defaults;
	settings.direct.characterReceivers = false;
	CHECK(settings.direct.CharacterMask() == kDynamicCaster);
	CHECK(settings.HistoryResetMask(defaults) == (kHitGI | kHitAO | kHitReflection));
	CHECK(json(settings).get<IlluminationSettings>() == settings);
	settings.direct.characterCasters = false;
	CHECK(settings.direct.CharacterMask() == 0u);
	CHECK(json(settings).get<IlluminationSettings>() == settings);
	settings.direct.characterReceivers = true;
	CHECK(settings.direct.CharacterMask() == kDynamicReceiver);
	CHECK(settings.HistoryResetMask(defaults) == (kHitGI | kHitReflection));
	CHECK(json(settings).get<IlluminationSettings>() == settings);
}

TEST_CASE("Shadow maps return whenever traced visibility stops arriving", "[dx12][direct]")
{
	ShadowMapReplacement replacement;
	CHECK_FALSE(replacement.Active(0));
	CHECK_FALSE(replacement.Skip(7));
	replacement.Deliver(10);
	CHECK(replacement.Active(10));
	CHECK(replacement.Skip(10 + replacement.kGraceFrames));
	CHECK_FALSE(replacement.Skip(11 + replacement.kGraceFrames));
	replacement.Deliver(20);
	replacement.Stop();
	CHECK_FALSE(replacement.Active(20));
	CHECK(replacement.Skipped() == 1);
	CHECK(replacement.Drawn() == 2);
	CHECK(replacement.LastDrawnFrame() == 11 + replacement.kGraceFrames);
	replacement.Deliver(UINT32_MAX);
	CHECK(replacement.Active(0));
	CHECK_FALSE(replacement.Active(1));

	replacement.Deliver(30);
	replacement.Expire(30);
	CHECK(replacement.Active(30));
	CHECK_FALSE(replacement.Active(31));
	replacement.Deliver(31);
	CHECK(replacement.Active(32));
	CHECK_FALSE(replacement.Active(33));
}

TEST_CASE("Direct light records keep energy and shadow choices", "[dx12][direct]")
{
	const auto lamp = Lamp();
	DX12::DirectLightingSettings settings;
	const LampSource plain{}, caster{ .authoredShadowCaster = true }, untraceable{ .authoredShadowCaster = true, .traceable = false };
	const auto packed = PackDirectLight(lamp, plain, settings).colorClearance;
	CHECK(packed.x == lamp.colorClearance.x);
	CHECK(packed.z == lamp.colorClearance.z);
	CHECK(packed.w == settings.fixtureClearance);
	CHECK(PackDirectLight(lamp, untraceable, settings).colorClearance.w < 0.0f);
	settings.allLampsCastShadows = false;
	CHECK(PackDirectLight(lamp, caster, settings).colorClearance.w == settings.fixtureClearance);
	CHECK(PackDirectLight(lamp, plain, settings).colorClearance.w < 0.0f);
	CHECK(PackDirectLight({}, caster, settings).colorClearance.w == 0.0f);
}

TEST_CASE("Only light fixtures let a lamp shine through them", "[dx12][direct]")
{
	constexpr float kCandlePlate = 30.0f, kShelf = 150.0f, kChandelier = 200.0f, kWall = 512.0f;
	CHECK(IsLampFixture(kCandlePlate, false));
	CHECK(IsLampFixture(kChandelier, true));
	CHECK_FALSE(IsLampFixture(kShelf, false));
	CHECK_FALSE(IsLampFixture(kWall, true));
}

TEST_CASE("Traced lamps name the object that holds them", "[dx12][direct]")
{
	const DX12::DirectLightingSettings settings;
	const LampSource candle{ .reference = 0x000C8FF9 };
	auto lamp = Lamp();
	CHECK(PackDirectLight(lamp, candle, settings).reference == candle.reference);
	lamp.spot = { 0, 0, 0, kDirectGlowCone };
	CHECK(PackDirectLight(lamp, candle, settings).reference == kHitAnyFixture);
}

TEST_CASE("Sun softness is the full width of the sun", "[dx12][direct]")
{
	CHECK(SunSpread(0.0f) == 0.0f);
	CHECK(SunSpread(90.0f) == Approx(1.0f));
}

TEST_CASE("Traced lamps carry a physical size", "[dx12][direct]")
{
	DX12::DirectLightingSettings settings;
	auto lamp = Lamp();
	const auto pack = [&](float reach) {
		lamp.positionRadius.w = reach;
		return PackDirectLight(lamp, {}, settings).attenuation;
	};
	CHECK(pack(512.0f).y == settings.lampSize);
	CHECK(pack(200.0f).y < pack(400.0f).y);
	CHECK(pack(1.0f).y > 0.0f);
	CHECK(pack(1.0e6f).y == 2.0f * settings.lampSize);
	settings.sizeByReach = false;
	CHECK(pack(200.0f).y == settings.lampSize);

	// An inverse-square falloff reads the second channel, so its size must not land there.
	for (const float sizeBias : { 0.0f, 25.0f }) {
		lamp.attenuation = { 1.0f, sizeBias, ISLMath::ScaledUnitsSq, 1.0f };
		CHECK(pack(200.0f).y == sizeBias);
		CHECK(pack(200.0f).w == settings.lampSize);
	}
}

TEST_CASE("Authored inverse-square sizes do not enlarge the traced emitter", "[dx12][direct]")
{
	const DX12::DirectLightingSettings settings;
	auto candle = Lamp(250.0f);
	const float plain = PackDirectLight(candle, {}, settings).attenuation.y;
	for (const float size : { 1.0f, 2.0f, 5.0f }) {
		candle.attenuation = { 1.0f, ISLMath::ScaledUnitsSq * size * size * 0.5f, ISLMath::ScaledUnitsSq, 1.0f };
		CHECK(PackDirectLight(candle, { .emitterRadius = std::sqrt(candle.attenuation.y) }, settings).attenuation.w == plain);
	}
}

TEST_CASE("Only carried lamps ignore nearby characters", "[dx12][direct]")
{
	DX12::DirectLightingSettings settings;
	const auto pack = [&](bool carried) { return PackDirectLight(Lamp(), { .carried = carried }, settings).colorClearance.w; };
	CHECK(pack(false) == settings.fixtureClearance);
	CHECK(pack(true) == settings.fixtureClearance + kDirectCarriedLamp);
	CHECK(settings.kFixtureClearance.maximum < kDirectCarriedLamp);
	settings.allLampsCastShadows = false;
	CHECK(pack(true) < 0.0f);
	// Bounced light skips a spotlight without a cone. Any other value would let it shine in all directions.
	CHECK(PackDirectLight(Lamp(), { .traceable = false }, settings).colorClearance.w == kDirectUntraceable);
	settings.allLampsCastShadows = true;
	CHECK(PackDirectLight(Lamp(), { .traceable = false }, settings).colorClearance.w == kDirectUntraceable);
}

TEST_CASE("Glowing surfaces become lamps of matching size and strength", "[dx12][direct]")
{
	const float3 white{ 1, 1, 1 }, up{ 0, 0, 1 };
	const auto sheet = [&](float side, bool closed) {
		std::vector<GlowSample> samples;
		constexpr int kCells = 16;
		const float cell = side / kCells;
		for (int x = 0; x < kCells; ++x)
			for (int y = 0; y < kCells; ++y)
				samples.push_back({ { (x + 0.5f) * cell, (y + 0.5f) * cell, 0 }, closed && (x + y) % 2 ? -up : up, white, cell * cell });
		return samples;
	};
	std::vector<GlowEmitter> emitters;
	auto panel = sheet(100, false);
	AppendGlowEmitters(panel, emitters);
	REQUIRE(emitters.size() == 1);
	CHECK(emitters[0].normal.z == Approx(1));
	CHECK(emitters[0].position.x == Approx(50));
	CHECK(emitters[0].position.z > 0);
	CHECK(emitters[0].radius == Approx(100 / std::sqrt(std::numbers::pi)));
	const float panelPower = emitters[0].intensity.x;
	CHECK(panelPower == Approx(0.5 * 100 * 100 / std::numbers::pi));

	emitters.clear();
	auto body = sheet(100, true);
	AppendGlowEmitters(body, emitters);
	REQUIRE(emitters.size() == 1);
	CHECK(emitters[0].normal == float3{});
	CHECK(emitters[0].intensity.x == Approx(panelPower / 2));

	// Splitting a long window must keep its light.
	emitters.clear();
	auto wide = sheet(600, false);
	AppendGlowEmitters(wide, emitters);
	CHECK(emitters.size() > 1);
	float total = 0;
	for (const auto& emitter : emitters)
		total += emitter.intensity.x;
	CHECK(total == Approx(0.5 * 600 * 600 / std::numbers::pi));

	emitters.clear();
	AppendGlowEmitters({}, emitters);
	CHECK(emitters.empty());
	std::vector<GlowSample> dark{ { {}, up, {}, 100 } };
	AppendGlowEmitters(dark, emitters);
	CHECK(emitters.empty());
}

TEST_CASE("A fire that already has a lamp is not lit twice", "[dx12][direct]")
{
	std::vector<GlowEmitter> emitters(3);
	for (size_t i = 0; i < emitters.size(); ++i) {
		emitters[i].position = { 1000.0f * i, 0, 0 };
		emitters[i].extent = 20;
		emitters[i].intensity = { 2000, 1000, 500 };
	}
	emitters[2].intensity = { 0.01f, 0, 0 };
	const std::vector<float3> lamps{ { 1000, 0, 70 } };
	CHECK(SelectGlowEmitters(emitters, {}, {}, 1.0f) == std::vector<uint32_t>{ 0, 1 });
	CHECK(SelectGlowEmitters(emitters, lamps, {}, 1.0f) == std::vector<uint32_t>{ 0 });
	CHECK(SelectGlowEmitters(emitters, {}, { 1000, 0, 0 }, 1.0f, 1) == std::vector<uint32_t>{ 1 });
	CHECK(SelectGlowEmitters(emitters, {}, {}, 0.0f).empty());
	CHECK(GlowReach(GlowFade(emitters[0], 4.0f)) == Approx(2 * GlowReach(GlowFade(emitters[0], 1.0f))));
	CHECK(GlowReach(1.0e9f) == 2048.0f);
}

TEST_CASE("A glowing object that moves carries its lamp along", "[dx12][direct]")
{
	GlowEmitter panel;
	panel.position = { 10, 0, 3 };
	panel.normal = { 0, 0, 1 };
	panel.radius = 5;
	panel.extent = 8;
	panel.intensity = { 4, 2, 1 };
	// Twice the size, turned so that its up side faces +X, and moved.
	const std::array<float, 12> transform{ 0, 0, 2, 100, 0, 2, 0, 200, -2, 0, 0, 300 };
	const auto placed = PlaceGlowEmitter(panel, transform);
	CHECK(placed.moving);
	CHECK(placed.position == float3{ 106, 200, 280 });
	CHECK(placed.normal == float3{ 1, 0, 0 });
	CHECK(placed.radius == 10.0f);
	CHECK(placed.extent == 16.0f);
	CHECK(placed.intensity == float3{ 16, 8, 4 });
	panel.normal = {};
	CHECK(PlaceGlowEmitter(panel, transform).normal == float3{});
}

TEST_CASE("Glowing surfaces keep their shadows when other lamps lose them", "[dx12][direct]")
{
	DX12::DirectLightingSettings settings;
	settings.allLampsCastShadows = false;
	const LampSource source{ .emitterRadius = 20.0f, .authoredShadowCaster = true };
	auto lamp = Lamp(300.0f);
	lamp.attenuation = { 1.0f, 400.0f, ISLMath::ScaledUnitsSq, 1.0f };
	lamp.spot = { 0, 0, 1, kDirectGlowCone };
	CHECK(PackDirectLight(lamp, source, settings).colorClearance.w == 1.0f);
	lamp.spot.z = 0;
	const auto body = PackDirectLight(lamp, source, settings);
	CHECK(body.colorClearance.w == source.emitterRadius + kDirectGlowClearance);
	CHECK(body.attenuation.w == source.emitterRadius);
}

TEST_CASE("Direct lighting rays reproduce camera projection", "[dx12][direct]")
{
	const float width = 1920.0f, height = 1080.0f;
	const auto projection = DirectX::XMMatrixPerspectiveFovLH(1.1f, width / height, 5.0f, 5000.0f);
	const auto world = DirectX::XMMatrixRotationRollPitchYaw(0.3f, 0.8f, 0.1f);
	// The engine stores column-vector matrices, so DirectXMath's row-vector results are transposed.
	DirectX::XMFLOAT4X4 inverseProjection, inverseView;
	DirectX::XMStoreFloat4x4(&inverseProjection, DirectX::XMMatrixTranspose(DirectX::XMMatrixInverse(nullptr, projection)));
	DirectX::XMStoreFloat4x4(&inverseView, DirectX::XMMatrixTranspose(world));
	const auto rays = BuildViewRays(inverseProjection, inverseView, uint32_t(width), uint32_t(height));

	const float px = 1500.0f, py = 200.0f, distance = 640.0f;
	const auto ray = DirectX::XMVectorSet(rays.corner.x + rays.column.x * px + rays.row.x * py,
		rays.corner.y + rays.column.y * px + rays.row.y * py, rays.corner.z + rays.column.z * px + rays.row.z * py, 0);
	const auto point = DirectX::XMVectorSetW(DirectX::XMVectorScale(DirectX::XMVector3Normalize(ray), distance), 1);
	DirectX::XMFLOAT4 clip;
	DirectX::XMStoreFloat4(&clip, DirectX::XMVector4Transform(point, DirectX::XMMatrixInverse(nullptr, world) * projection));
	CHECK(clip.w > 0);
	CHECK(std::abs((clip.x / clip.w * 0.5f + 0.5f) * width - px) < 0.05f);
	CHECK(std::abs((0.5f - clip.y / clip.w * 0.5f) * height - py) < 0.05f);
}

TEST_CASE("A shifted matrix projects positions measured from the new origin", "[dx12][direct]")
{
	const auto projection = DirectX::XMMatrixPerspectiveFovRH(1.1f, 16.0f / 9.0f, 5.0f, 9000.0f);
	const auto view = DirectX::XMMatrixLookAtRH(DirectX::XMVectorSet(40, -25, 12, 1), DirectX::XMVectorSet(300, 200, 0, 1), DirectX::XMVectorSet(0, 0, 1, 0));
	DirectX::XMFLOAT4X4 matrix;
	DirectX::XMStoreFloat4x4(&matrix, DirectX::XMMatrixTranspose(view * projection));
	const std::array offset{ 70.0f, -8.0f, 3.5f };
	const auto shifted = TranslateInput(matrix, offset);
	const std::array point{ 210.0f, 190.0f, -6.0f };
	for (int row = 0; row < 4; ++row) {
		float expected = matrix.m[row][3], actual = shifted.m[row][3];
		for (int axis = 0; axis < 3; ++axis) {
			expected += matrix.m[row][axis] * (point[axis] + offset[axis]);
			actual += shifted.m[row][axis] * point[axis];
		}
		CHECK(actual == Approx(expected).margin(0.01));
	}
}

TEST_CASE("The direct lighting volume stays centred across negative cells", "[dx12][direct]")
{
	const float4 eye{ -1.0f, 25.0f, -20000.0f, 0.0f };
	for (uint32_t cascade = 0; cascade < kDirectVolumeCascades; ++cascade) {
		const auto origin = DirectVolumeOrigin(eye, cascade);
		const float cell = DirectVolumeCell(cascade);
		CHECK((cascade == 0 || cell > DirectVolumeCell(cascade - 1)));
		for (const auto [first, position] : { std::pair{ origin[0], eye.x }, std::pair{ origin[1], eye.y }, std::pair{ origin[2], eye.z } }) {
			const float centre = (float(first) + kDirectVolumeSide / 2) * cell;
			CHECK(centre <= position);
			CHECK(position < centre + cell);
		}
	}
}

TEST_CASE("Glowing surfaces hand their hue to lamps in gamma space", "[dx12][direct]")
{
	constexpr float kGamma = 2.2f, kGreen = 0.6f;
	GlowEmitter emitter;
	emitter.intensity = { 4.0f, 4.0f * std::pow(kGreen, kGamma), 0.0f };
	const auto color = GlowLampColor(emitter);
	CHECK(color.x == Approx(1.0f));
	CHECK(color.y == Approx(kGreen));
	CHECK(color.z == 0.0f);
}

TEST_CASE("Traced interiors drop the game's ambient light unless asked to keep it", "[dx12][direct]")
{
	CHECK(DX12::DirectLightingSettings{}.authoredFill == 0.0f);
	CHECK(nlohmann::json{ { "authoredFill", 0.25f } }.get<DX12::DirectLightingSettings>().authoredFill == 0.25f);
	CHECK(nlohmann::json{ { "authoredFill", 7.0f } }.get<DX12::DirectLightingSettings>().authoredFill == 1.0f);
}

TEST_CASE("Illumination distinguishes response maps from legacy environment masks", "[dx12][scene-prep]")
{
	using DX12::IlluminationResponsePath;
	CHECK(IlluminationResponsePath("Data/Textures/PBR/Rock_RMAOS.DDS", false) == "textures\\pbr\\rock_rmaos.dds");
	CHECK(IlluminationResponsePath("PBR/Armour/Surface.dds", true) == "textures\\pbr\\armour\\surface.dds");
	CHECK(IlluminationResponsePath("PBR/Armour/Surface.dds", false).empty());
	CHECK(IlluminationResponsePath("armour_m.dds", false).empty());
	CHECK(IlluminationResponsePath("rock_rmaos.dds.old", true).empty());
	CHECK(IlluminationResponsePath("textures/../rock_rmaos.dds", true).empty());
	CHECK(IlluminationResponsePath("rock|mask_rmaos.dds", false).empty());
	CHECK(IlluminationResponsePath("", true).empty());
	CHECK(IlluminationResponsePath(nullptr, false).empty());
}

TEST_CASE("Illumination keeps RMAOS channels linear and specular independent of coverage", "[dx12][scene-prep]")
{
	using namespace DirectX;
	const auto key = DX12::IlluminationResponseKey("rock_rmaos.dds");
	std::string_view path = key;
	DX12::IlluminationCrop crop;
	REQUIRE(crop.Parse(path));
	CHECK(path == "rock_rmaos.dds");
	REQUIRE(crop.response);
	CHECK_FALSE(crop.mask);
	CHECK_FALSE(crop.alphaWeighted);

	constexpr std::array<uint32_t, 2> texels{ 0x00402040u, 0xff8060c0u };
	ScratchImage image;
	REQUIRE(SUCCEEDED(image.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, texels.size(), 1, 1, 1)));
	std::memcpy(image.GetPixels(), texels.data(), sizeof(texels));
	Blob dds;
	REQUIRE(SUCCEEDED(SaveToDDSMemory(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DDS_FLAGS_FORCE_DX10_EXT, dds)));
	DX12::IlluminationTexture tile;
	REQUIRE(DX12::ReadIlluminationMip(dds.GetBufferSize(), ReadDDS(dds), tile, crop));
	REQUIRE(tile.valid);
	CHECK(tile.mask.empty());
	CHECK(tile.pixels.front() == texels.front());
	CHECK(tile.pixels.back() == texels.back());
	CHECK(tile.average.x == Approx(128.f / 255).margin(0.00001f));
	CHECK(tile.average.y == Approx(64.f / 255).margin(0.00001f));
	CHECK(tile.average.z == Approx(96.f / 255).margin(0.00001f));
	CHECK(tile.averageAlpha == Approx(.5f));

	REQUIRE(crop.Parse(path));
	CHECK_FALSE(crop.response);
	REQUIRE(DX12::ReadIlluminationMip(dds.GetBufferSize(), ReadDDS(dds), tile, crop));
	CHECK(tile.average.x < 0.4f);
}

TEST_CASE("Illumination keeps painted material weights and uses a dominant fallback", "[dx12][scene-prep]")
{
	auto layers = std::make_shared<DX12::IlluminationLayers>();
	(*layers)[0].path = (*layers)[1].path = "rock.dds";
	(*layers)[0].responsePath = "dry_rmaos.dds";
	(*layers)[1].responsePath = "wet_rmaos.dds";
	auto landscape = std::make_shared<DX12::IlluminationLandscape>();
	landscape->weightOffset = sizeof(uint32_t);
	landscape->layers = layers;
	DX12::IlluminationSource source;
	source.landscape = landscape;
	source.uvOffset = 0;
	constexpr uint32_t stride = sizeof(uint32_t) * 3;
	constexpr std::array<uint8_t, 2 * stride> weights{ 0, 0, 0, 0, 0, 255, 0, 0, 0, 0, 12, 42,
		0, 0, 0, 0, 128, 127 };
	const auto wet = source.Decode(weights, stride);
	REQUIRE(wet->parts.size() == 1);
	CHECK(wet->parts.front().responsePath == (*layers)[1].responsePath);
	CHECK(wet->parts.front().responseScales == kHitUnitScales);
	CHECK(wet->parts.front().layers == layers);
	REQUIRE(wet->vertexData.size() == 2);
	CHECK(wet->vertexData[0][0] == 0xff00u);
	CHECK(wet->vertexData[0][1] == 0u);
	CHECK(wet->vertexData[1][0] == 0x7f80u);
	CHECK(wet->NeedsHitUVs(true));
	CHECK_FALSE(wet->NeedsHitUVs(false));
	CHECK(wet->Bytes() <= source.DecodedBytes(2));
	auto changed = weights;
	changed[4] = 255;
	changed[5] = 0;
	const auto dry = source.Decode(changed, stride);
	CHECK(dry->parts.front().responsePath == (*layers)[0].responsePath);
	CHECK(dry->uvKey != wet->uvKey);
	CHECK_FALSE(wet->SameMovingSurface(*dry));
}

TEST_CASE("Illumination vertex colours retain actor offsets and participate in reuse", "[dx12][scene-prep]")
{
	DX12::IlluminationSource source;
	source.uvOffset = 0;
	source.colorOffset = sizeof(uint32_t);
	auto physical = std::make_shared<DX12::IlluminationPhysical>();
	physical->normalPath = "shield_n.dds";
	physical->params.flags = kPhysicalMarked | kPhysicalVertexColor;
	source.material.physical = physical;
	constexpr std::array<uint8_t, 8> vertex{ 0, 0, 0, 0, 1, 2, 3, 4 };
	auto capture = source.Decode(vertex, uint32_t(vertex.size()));
	CHECK(capture->Bytes() <= source.DecodedBytes(1));
	auto copy = *capture;
	copy.parts[0].physical = std::make_shared<const DX12::IlluminationPhysical>(*physical);
	CHECK(capture->SameMovingSurface(copy));
	physical->params.flags |= kPhysicalFuzz;
	CHECK_FALSE(capture->SameMovingSurface(copy));
	DX12::IlluminationCapture actor;
	actor.Append(std::move(copy), 1, 3, 1);
	REQUIRE(actor.vertexData.size() == 4);
	CHECK(actor.vertexData[2][0] == UINT32_MAX);
	CHECK(actor.vertexData[3][0] == 0x04030201u);
}

TEST_CASE("Illumination separates glow, response and coverage even on the same DDS", "[dx12][scene-prep]")
{
	using Crop = DX12::IlluminationCrop;
	const std::string source = "textures/shared.dds";
	const auto visible = DX12::IlluminationCropKey(source, 0, 0, 1, 1);
	const auto glow = DX12::IlluminationMapKey(visible, Crop::kGlowSuffix);
	const auto response = DX12::IlluminationResponseKey(visible);
	CHECK(glow != source);
	CHECK(glow != response);
	CHECK(glow != visible);
	CHECK(DX12::IlluminationMapKey({}, Crop::kGlowSuffix).empty());
	std::string_view path = glow;
	Crop crop;
	REQUIRE(crop.Parse(path));
	CHECK(path == source);
	CHECK(crop.glow);
	CHECK_FALSE(crop.Linear());
	CHECK_FALSE(crop.alphaWeighted);
	path = response;
	REQUIRE(crop.Parse(path));
	CHECK(path == source);
	CHECK(crop.response);
	CHECK(crop.Linear());
	CHECK_FALSE(crop.glow);
	path = visible;
	REQUIRE(crop.Parse(path));
	CHECK(crop.alphaWeighted);
	CHECK_FALSE(crop.Linear());
	CHECK_FALSE(crop.glow);
	path = "textures/shared.dds|e|r";
	CHECK_FALSE(crop.Parse(path));
}

TEST_CASE("Illumination streams the requested DDS level while retaining a separate coarse representation", "[dx12][scene-prep]")
{
	using namespace DirectX;
	constexpr uint32_t base = DX12::IlluminationTexture::kSide;
	constexpr std::array<uint8_t, 3> levels{ 17, 81, 135 };
	ScratchImage image;
	REQUIRE(SUCCEEDED(image.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, base * 4, base * 4, 1, levels.size())));
	for (size_t i = 0; i < levels.size(); ++i) {
		const auto* level = image.GetImage(i, 0, 0);
		REQUIRE(level);
		std::memset(level->pixels, levels[i], level->slicePitch);
	}
	Blob dds;
	REQUIRE(SUCCEEDED(SaveToDDSMemory(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DDS_FLAGS_FORCE_DX10_EXT, dds)));
	DX12::IlluminationCrop crop;
	std::string_view path = "wall.dds|h";
	REQUIRE(crop.Parse(path));
	REQUIRE(crop.Linear());
	DX12::IlluminationTexture tile;
	REQUIRE(DX12::ReadIlluminationMip(dds.GetBufferSize(), ReadDDS(dds), tile, crop, base * 2));
	CHECK(tile.mip == 1);
	CHECK(tile.side == base * 2);
	REQUIRE(tile.detail.size() == tile.side * tile.side);
	CHECK((tile.detail.front() & UINT8_MAX) == levels[1]);
	CHECK(tile.averageAlpha == Approx(float(levels[1]) / UINT8_MAX));
	REQUIRE(DX12::ReadIlluminationMip(dds.GetBufferSize(), ReadDDS(dds), tile, crop));
	CHECK(tile.mip == 2);
	CHECK(tile.detail.empty());
	CHECK((tile.pixels.back() & UINT8_MAX) == levels[2]);
	REQUIRE(DX12::ReadIlluminationMip(dds.GetBufferSize(), ReadDDS(dds), tile, crop, DX12::IlluminationTexture::kMaxSide));
	CHECK(tile.mip == 0);
	CHECK(tile.side == base * 4);
	CHECK_FALSE(DX12::ReadIlluminationMip(dds.GetBufferSize(), ReadDDS(dds), tile, crop, base + 1));
	CHECK_FALSE(DX12::ReadIlluminationMip(dds.GetBufferSize(), ReadDDS(dds), tile, crop, DX12::IlluminationTexture::kMaxSide * 2));
}

TEST_CASE("Illumination reconstructs the positive hemisphere of BC5 tangent normals", "[dx12][scene-prep]")
{
	using namespace DirectX;
	ScratchImage image;
	constexpr size_t block = 4;
	REQUIRE(SUCCEEDED(image.Initialize2D(DXGI_FORMAT_BC5_UNORM, block, block, 1, 1)));
	constexpr std::array<uint8_t, 16> flat{ 128, 128, 0, 0, 0, 0, 0, 0, 128, 128 };
	REQUIRE(image.GetPixelsSize() == flat.size());
	std::memcpy(image.GetPixels(), flat.data(), flat.size());
	Blob dds;
	REQUIRE(SUCCEEDED(SaveToDDSMemory(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DDS_FLAGS_FORCE_DX10_EXT, dds)));
	DX12::IlluminationCrop crop;
	std::string_view path = "wall_n.dds|n";
	REQUIRE(crop.Parse(path));
	REQUIRE(crop.normal);
	DX12::IlluminationTexture tile;
	REQUIRE(DX12::ReadIlluminationMip(dds.GetBufferSize(), ReadDDS(dds), tile, crop));
	CHECK(tile.average.x == Approx(.5f).margin(.005f));
	CHECK(tile.average.y == Approx(.5f).margin(.005f));
	CHECK(tile.average.z > .99f);
	CHECK_FALSE(DX12::ReadIlluminationMip(dds.GetBufferSize(), ReadDDS(dds), tile));
}

TEST_CASE("Window masks keep narrow bars sharp and average them for coarse readers", "[dx12][scene-prep]")
{
	using namespace DirectX;
	using DX12::IlluminationTexture;
	constexpr size_t side = IlluminationTexture::kMaskSide, coarse = IlluminationTexture::kMaskCoarseSide;
	constexpr size_t period = 8, bar = 2;
	ScratchImage image;
	REQUIRE(SUCCEEDED(image.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, side, side * 4, 1, 1)));
	const auto* first = image.GetImage(0, 0, 0);
	REQUIRE(first);
	for (size_t y = 0; y < first->height; ++y)
		for (size_t x = 0; x < side; ++x) {
			const uint32_t texel = x % period < bar ? 0xff000000 : 0;
			std::memcpy(first->pixels + y * first->rowPitch + x * sizeof(texel), &texel, sizeof(texel));
		}
	Blob dds;
	REQUIRE(SUCCEEDED(SaveToDDSMemory(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DDS_FLAGS_NONE, dds)));
	const auto key = DX12::IlluminationMaskKey("window_mask.dds|0000000080008000");
	DX12::IlluminationCrop crop;
	std::string_view path = key;
	REQUIRE(crop.Parse(path));
	CHECK(path == "window_mask.dds");
	CHECK(crop.mask);
	IlluminationTexture tile;
	const auto read = ReadDDS(dds);
	REQUIRE(DX12::ReadIlluminationMip(dds.GetBufferSize(), read, tile, crop));
	const auto& mask = tile.mask;
	REQUIRE(mask.size() == side * side + coarse * coarse);
	CHECK(mask[0] == 0);
	CHECK(mask[bar] == UINT8_MAX);
	CHECK(mask[side * (side - 1) + period] == 0);
	constexpr float open = 1.0f - float(bar) / float(period);
	CHECK(mask[side * side] == Approx(open * UINT8_MAX).margin(1));
	CHECK(mask.back() == Approx(open * UINT8_MAX).margin(1));
	CHECK(tile.average.x == Approx(open));
	REQUIRE(DX12::ReadIlluminationMip(dds.GetBufferSize(), read, tile));
	CHECK(tile.mask.empty());
}

TEST_CASE("Actor capture honors live body partition visibility and keeps missing tables compatible", "[dx12][character]")
{
	struct Partition
	{
		bool visible = false;
	};
	std::array<Partition, 64> parts{};
	CHECK(VisibleSkinPartitions(3, 3, parts.data()) == 0u);
	parts[0].visible = parts[2].visible = true;
	CHECK(VisibleSkinPartitions(3, 3, parts.data()) == 5u);
	parts.back().visible = true;
	CHECK(VisibleSkinPartitions(64, 64, parts.data()) == (uint64_t{ 1 } << 63 | 5u));
	CHECK(VisibleSkinPartitions(3, 2, parts.data()) == UINT64_MAX);
	CHECK(VisibleSkinPartitions(3, -1, parts.data()) == UINT64_MAX);
	CHECK(VisibleSkinPartitions(3, 3, static_cast<const Partition*>(nullptr)) == UINT64_MAX);
}

TEST_CASE("Opaque direct lighting requires a compatible part and an intact draw marker", "[dx12][direct]")
{
	using namespace DX12;
	IlluminationPart armor{ .flags = kIlluminationActorPart };
	CHECK(armor.DirectOwner(false) == 0u);
	CHECK(armor.DirectOwner(true) == kIlluminationPhysicalPart);
	armor.flags |= kIlluminationCasterOnly;
	CHECK(armor.DirectOwner(true) == 0u);
	armor.flags = kIlluminationActorPart;
	armor.alphaCutoff = 1;
	CHECK(armor.DirectOwner(true) == 0u);
	armor.alphaCutoff = 0;
	auto surface = std::make_shared<IlluminationPhysical>();
	armor.physical = surface;
	surface->params.flags = kPhysicalParallax;
	CHECK(armor.DirectOwner(false) == kIlluminationExtendedPart);
	surface->params.flags = kPhysicalMarked | kPhysicalCoat;
	CHECK(armor.DirectOwner(false) == kIlluminationPhysicalPart);
	surface->params.flags |= kPhysicalSkin;
	CHECK(armor.DirectOwner(true) == 0u);

	STATIC_REQUIRE(IlluminationDirectOwned(kIlluminationOwnedOffset + kIlluminationDryMask));
	STATIC_REQUIRE(IlluminationDirectOwned(kIlluminationOwnedOffset + kIlluminationExtendedMask));
	STATIC_REQUIRE_FALSE(IlluminationDirectOwned(kIlluminationDryMask));
	STATIC_REQUIRE_FALSE(IlluminationDirectOwned(kIlluminationOwnedOffset + kIlluminationBloodMask));
	STATIC_REQUIRE_FALSE(IlluminationDirectOwned(kIlluminationMismatchOffset + kIlluminationDryMask));
	STATIC_REQUIRE(IlluminationActorMismatch(kIlluminationMismatchOffset));
}

TEST_CASE("Caster-only actor shells force per-part visibility without requesting alpha textures", "[dx12][character]")
{
	STATIC_REQUIRE((DX12::kIlluminationCasterOnly & DX12::kIlluminationPhysicalLayerMask) == 0);
	DX12::IlluminationCapture actor;
	actor.parts.emplace_back();
	actor.parts.push_back({ .firstTriangle = 12 });
	const auto opaque = actor;
	CHECK_FALSE(actor.HasCutout());
	actor.parts.back().flags = DX12::kIlluminationCasterOnly;
	CHECK(actor.HasCutout());
	CHECK_FALSE(actor.HasTranslucent());
	CHECK_FALSE(actor.NeedsHitUVs(false));
	CHECK_FALSE(actor.SameMovingSurface(opaque));
	actor.parts.front().alphaCutoff = 128;
	CHECK(actor.HasCutout());
	CHECK(actor.NeedsHitUVs(false));
}

TEST_CASE("Blended glass tints light without blocking shadow, camera or bounce rays", "[dx12][scene-prep][direct]")
{
	using enum GeometryRejection;
	const auto glass = WithIlluminationCoverage({ false, false, Blended }, false, false, true);
	CHECK(glass.illuminationOnly);
	CHECK(glass.translucent);
	CHECK_FALSE(glass.receiver);
	CHECK_FALSE(glass.caster);
	const auto mask = StaticGeometryMask(true, glass.receiver, glass.caster, true, glass.translucent);
	CHECK(mask == kTranslucentCaster);
	CHECK((mask & (kAllCasters | kStaticCasters | kStaticReceivers | kIlluminationGeometry)) == 0);
	for (auto reason : { Hidden, NonLighting, VisualEffect, Billboard, UnbakedAlpha })
		CHECK_FALSE(WithIlluminationCoverage({ false, false, reason }, false, false, true).translucent);
	CHECK_FALSE(WithIlluminationCoverage({ false, false, Blended }, true, false, true).translucent);
	const auto solid = WithIlluminationCoverage({ true, true, None }, false, false, true);
	CHECK(solid.caster);
	CHECK_FALSE(solid.translucent);

	CHECK(DX12::TranslucentOpacity(0.0f) == 0);
	CHECK(DX12::TranslucentOpacity(1.0f) == DX12::kIlluminationOpacityScale);
	CHECK(DX12::TranslucentOpacity(7.0f) == DX12::kIlluminationOpacityScale);
	CHECK(DX12::TranslucentOpacity(std::numeric_limits<float>::quiet_NaN()) == DX12::kIlluminationOpacityScale);
	CHECK((DX12::TranslucentSurface(true) & DX12::kIlluminationGlass) != 0);
	CHECK((DX12::TranslucentSurface(false) & DX12::kIlluminationGlass) == 0);

	DX12::IlluminationCapture capture;
	capture.parts.push_back({ .flags = DX12::TranslucentSurface(true), .alphaCutoff = DX12::TranslucentOpacity(0.5f) });
	CHECK(capture.HasTranslucent());
	CHECK_FALSE(capture.HasCutout());
	capture.parts.front().flags = 0;
	CHECK_FALSE(capture.HasTranslucent());
	CHECK(capture.HasCutout());
}

TEST_CASE("Tracing receives every lamp the raster lights with", "[dx12][direct]")
{
	constexpr size_t busyRoom = 69;
	STATIC_REQUIRE(busyRoom > kClusterDirectIndices);
	CHECK(TracedLampCount(busyRoom, busyRoom) == busyRoom);
	CHECK(TracedLampCount(busyRoom, busyRoom - 1) == busyRoom - 1);
	CHECK(TracedLampCount(0, 0) == 0);
	CHECK(TracedLampCount(kClusterLightLimit + 1, kClusterLightLimit + 1) == kClusterLightLimit);
}
