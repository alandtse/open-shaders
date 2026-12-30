#include "Features/DX12/DX12MeshKey.h"
#include "Features/DX12/IlluminationCoverage.h"
#include "Features/DX12/IlluminationMaterialPolicy.h"
#include "Features/DX12/MemoryHeadroomPolicy.h"
#include "Features/DX12/NativeCasterSource.h"
#include "Features/DX12/ReferencePlacement.h"
#include "Features/DX12/ScenePrepMath.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <vector>

using Catch::Approx;

TEST_CASE("Legacy displacement and complex masks retain their own response", "[dx12][scene-prep]")
{
	using namespace DX12;
	CHECK(IlluminationLegacyMap(R"(textures\stone\height.DDS)"));
	CHECK(IlluminationLegacyMap("stone_m.dds"));
	CHECK_FALSE(IlluminationLegacyMap("stone_RmAOS.dds"));
	CHECK_FALSE(IlluminationLegacyMap("stone_m.dds|m"));
	CHECK_FALSE(IlluminationLegacyMap(""));
	CHECK(IlluminationResponsePath("stone_m.dds", false).empty());

	const auto stone = IlluminationLegacyResponse(true, 30.f, 1.f);
	CHECK(stone[0] == Approx(0.5f));
	CHECK(stone[1] == Approx(0.04f));
	const auto matte = IlluminationLegacyResponse(false, 30.f, 1.f);
	CHECK(matte[0] == 1.f);
	CHECK(matte[1] == 0.f);
	CHECK(IlluminationLegacyResponse(true, -10.f, 50.f)[1] == Approx(0.95f));
	CHECK(IlluminationLegacyResponse(true, std::numeric_limits<float>::quiet_NaN(), 1.f)[1] == 0.f);
}

TEST_CASE("Preparation bounds retain unknown coverage and honor tile edges", "[dx12][scene-prep]")
{
	DX12::PreparationBounds bounds;
	CHECK(bounds.MayOverlap(50, 50, 4096));
	CHECK_FALSE(bounds.IncludeSphere(0, 0, 0));
	REQUIRE(bounds.IncludeSphere(-4096, -4096, 128));
	CHECK(bounds.MayOverlap(-2, -2, 4096));
	CHECK(bounds.MayOverlap(-1, -1, 4096));
	CHECK_FALSE(bounds.MayOverlap(0, 0, 4096));
	bounds.Include(65536, 65536);
	CHECK(bounds.MayOverlap(16, 16, 4096));
}

TEST_CASE("ResolveMeshLODSlice handles progressive and single-level LOD counts", "[dx12][scene-prep]")
{
	using DX12::ResolveMeshLODSlice;

	const std::array<uint32_t, 3> counts{ 4u, 2u, 1u };
	const auto progressive = ResolveMeshLODSlice(0x02u, counts, 7u);
	REQUIRE(progressive);
	CHECK(progressive->first == 0u);
	CHECK(progressive->second == 21u);

	const auto singleLod0 = ResolveMeshLODSlice(0x82u, counts, 7u);
	REQUIRE(singleLod0);
	CHECK(singleLod0->first == 0u);
	CHECK(singleLod0->second == 12u);

	const std::array<uint32_t, 3> missingLod0{ 0u, 3u, 1u };
	const auto singleLod1 = ResolveMeshLODSlice(0x81u, missingLod0, 4u);
	REQUIRE(singleLod1);
	CHECK(singleLod1->first == 0u);
	CHECK(singleLod1->second == 9u);

	CHECK_FALSE(ResolveMeshLODSlice(0x83u, missingLod0, 4u));
	CHECK_FALSE(ResolveMeshLODSlice(0x82u, std::array<uint32_t, 3>{ 0u, 2u, 5u }, 4u));
	CHECK_FALSE(ResolveMeshLODSlice(0x00u, std::array<uint32_t, 3>{ 0u, 0u, 0u }, 0u));
}

TEST_CASE("World readback fills only discarded mesh streams", "[dx12][scene-prep]")
{
	using DX12Native::NeedsWorldReadback;

	CHECK(NeedsWorldReadback(false, false, true, true));
	CHECK(NeedsWorldReadback(true, false, false, true));
	CHECK(NeedsWorldReadback(false, true, true, false));
	CHECK_FALSE(NeedsWorldReadback(true, true, true, true));
	CHECK_FALSE(NeedsWorldReadback(false, true, false, true));
	CHECK_FALSE(NeedsWorldReadback(true, false, true, false));
	CHECK_FALSE(NeedsWorldReadback(false, false, false, false));

	const uint32_t cpu = 1, gpu = 2;
	CHECK(DX12::CasterStreamIdentity(&cpu, &gpu) == reinterpret_cast<uintptr_t>(&cpu));
	CHECK(DX12::CasterStreamIdentity(nullptr, &gpu) == reinterpret_cast<uintptr_t>(&gpu));
	CHECK(DX12::CasterStreamIdentity(nullptr, nullptr) == 0);
}

TEST_CASE("GPU world capture copies active index ranges in bytes without overflow", "[dx12][scene-prep]")
{
	using namespace DX12Native;
	std::vector<IlluminationSlice> slices;
	REQUIRE(AddIlluminationSegment(slices, 5, true, false, 0, 1));
	REQUIRE(AddIlluminationSegment(slices, 5, false, false, 3, 2));
	REQUIRE(AddIlluminationSegment(slices, 5, true, false, 9, 1));
	REQUIRE(AddIlluminationSegment(slices, 5, true, false, 12, 1));
	REQUIRE(slices.size() == 2);
	CHECK(slices.back().first == 9);
	CHECK(slices.back().count == 6);
	const auto first = slices.back().first * sizeof(uint16_t);
	const auto bytes = slices.back().count * sizeof(uint16_t);
	CHECK(ValidReadbackRange(first, bytes, 30));
	CHECK_FALSE(ValidReadbackRange(first, bytes, 29));
	CHECK_FALSE(ValidReadbackRange(0, 0, 30));
	CHECK_FALSE(ValidReadbackRange(UINT64_MAX, 2, UINT32_MAX));
	CHECK_FALSE(ValidReadbackRange(1, UINT64_MAX, UINT32_MAX));
	CHECK_FALSE(AddIlluminationSegment(slices, 5, true, false, 12, 2));
}

TEST_CASE("DecodeRawMeshBuffers unpacks strided vertices and validates indices", "[dx12][scene-prep]")
{
	using DX12::DecodeRawMeshBuffers;

	constexpr uint32_t kStride = 36u;
	std::vector<uint8_t> rawVerts(3u * kStride, 0xCCu);
	const std::array<float3, 3> expectedPos{
		float3{ 1.0f, 2.0f, 3.0f },
		float3{ -4.0f, 5.5f, 6.0f },
		float3{ 7.0f, -8.0f, 9.25f }
	};
	for (size_t i = 0; i < expectedPos.size(); ++i)
		std::memcpy(rawVerts.data() + i * kStride, &expectedPos[i], sizeof(float3));

	const std::array<uint16_t, 6> rawIndices{ 0, 1, 2, 2, 1, 0 };
	std::vector<float3> positions;
	std::vector<uint32_t> indices;

	REQUIRE(DecodeRawMeshBuffers(rawVerts.data(), 3u, kStride, rawIndices.data(), 3u, 3u, positions, indices));
	REQUIRE(positions.size() == 3u);
	CHECK(positions[0].x == 1.0f);
	CHECK(positions[1].y == 5.5f);
	CHECK(positions[2].z == 9.25f);
	CHECK(indices == std::vector<uint32_t>{ 2u, 1u, 0u });

	const std::array<uint16_t, 3> badIndices{ 0, 3, 1 };
	CHECK_FALSE(DecodeRawMeshBuffers(rawVerts.data(), 3u, kStride, badIndices.data(), 0u, 3u, positions, indices));
	CHECK_FALSE(DecodeRawMeshBuffers(rawVerts.data(), 3u, 12u, rawIndices.data(), 0u, 3u, positions, indices));
	CHECK_FALSE(DecodeRawMeshBuffers(rawVerts.data(), 3u, kStride, rawIndices.data(), 0u, 4u, positions, indices));

	const float nanVal = std::numeric_limits<float>::quiet_NaN();
	std::memcpy(rawVerts.data() + kStride + 4, &nanVal, sizeof(float));
	CHECK_FALSE(DecodeRawMeshBuffers(rawVerts.data(), 3u, kStride, rawIndices.data(), 0u, 3u, positions, indices));
}

TEST_CASE("Affine placement, composition, and 3x4 inversion checks match NiTransform", "[dx12][scene-prep]")
{
	using DX12::ComposeAffine;
	using DX12::IsInvertibleTransform3x4;
	using DX12::PlacementFromEulerXYZ;
	using DX12::TransformToRows3x4;

	constexpr float kHalfPi = std::numbers::pi_v<float> * 0.5f;
	const auto parent = PlacementFromEulerXYZ({ 100.0f, 200.0f, 300.0f }, { 0.0f, 0.0f, kHalfPi }, 2.0f);
	REQUIRE(parent);

	const auto child = PlacementFromEulerXYZ({ 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f }, 0.5f);
	REQUIRE(child);

	const auto combined = ComposeAffine(*parent, *child);
	const auto rows = TransformToRows3x4(combined);
	CHECK(IsInvertibleTransform3x4(rows));
	CHECK(rows[0] == Approx(0.0f).margin(1e-5f));
	CHECK(rows[1] == Approx(1.0f).margin(1e-5f));
	CHECK(rows[4] == Approx(-1.0f).margin(1e-5f));
	CHECK(rows[5] == Approx(0.0f).margin(1e-5f));
	CHECK(rows[10] == Approx(1.0f).margin(1e-5f));
	CHECK(rows[3] == Approx(100.0f).margin(1e-4f));
	CHECK(rows[7] == Approx(198.0f).margin(1e-4f));
	CHECK(rows[11] == Approx(300.0f).margin(1e-4f));

	CHECK_FALSE(PlacementFromEulerXYZ({ 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f }, 0.0f));
	CHECK_FALSE(PlacementFromEulerXYZ({ std::numeric_limits<float>::infinity(), 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f }, 1.0f));

	std::array<float, 12> singular{};
	CHECK_FALSE(IsInvertibleTransform3x4(singular));
}

TEST_CASE("NormalizeNifPath enforces meshes prefix and rejects traversal", "[dx12][scene-prep]")
{
	using DX12::NormalizeNifPath;

	CHECK(NormalizeNifPath("  Architecture/Whiterun/Tower.nif  ") == "meshes\\Architecture\\Whiterun\\Tower.nif");
	CHECK(NormalizeNifPath("MeShEs\\Clutter\\Pot01.NIF") == "meshes\\Clutter\\Pot01.NIF");

	CHECK_FALSE(NormalizeNifPath(""));
	CHECK_FALSE(NormalizeNifPath("meshes\\..\\secret.nif"));
	CHECK_FALSE(NormalizeNifPath("meshes\\.\\pot.nif"));
	CHECK_FALSE(NormalizeNifPath("meshes\\\\pot.nif"));
	CHECK_FALSE(NormalizeNifPath("\\meshes\\pot.nif"));
	CHECK_FALSE(NormalizeNifPath("C:\\meshes\\pot.nif"));
	CHECK_FALSE(NormalizeNifPath("meshes\\pot.dds"));
	CHECK_FALSE(NormalizeNifPath("meshes\\bad\npath.nif"));
	CHECK_FALSE(NormalizeNifPath("meshes\\" + std::string(260, 'a') + ".nif"));
}

TEST_CASE("Subcell overlap, cell windows, and shape identities handle negative tiles", "[dx12][scene-prep]")
{
	using DX12::InCandidateHaloXY;
	using DX12::InsideSubcellXY;
	using DX12::MakeShapeIdentity;
	using DX12::OverlapsSubcellXY;
	using DX12::SubcellExteriorCellWindow;

	CHECK(InsideSubcellXY(0.0, 0.0, 0, 0, 4096));
	CHECK_FALSE(InsideSubcellXY(4096.0, 0.0, 0, 0, 4096));
	CHECK(InsideSubcellXY(-1.0, -4096.0, -1, -1, 4096));
	CHECK(InCandidateHaloXY(-8192.0, 12287.0, 0, 0, 4096, 2));
	CHECK_FALSE(InCandidateHaloXY(-8193.0, 0.0, 0, 0, 4096, 2));

	const std::array<float, 12> crossingTransform{
		1.0f, 0.0f, 0.0f, -10.0f,
		0.0f, 1.0f, 0.0f, 100.0f,
		0.0f, 0.0f, 1.0f, 0.0f
	};
	const std::vector<float3> meshVerts{ { -5.0f, 0.0f, 0.0f }, { 25.0f, 10.0f, 0.0f } };
	const auto overlaps = OverlapsSubcellXY(meshVerts, crossingTransform, 0, 0, 4096);
	REQUIRE(overlaps);
	CHECK(*overlaps);

	const std::array<float, 12> farTransform{
		1.0f, 0.0f, 0.0f, -100.0f,
		0.0f, 1.0f, 0.0f, 100.0f,
		0.0f, 0.0f, 1.0f, 0.0f
	};
	const auto disjoint = OverlapsSubcellXY(meshVerts, farTransform, 0, 0, 4096);
	REQUIRE(disjoint);
	CHECK_FALSE(*disjoint);

	const std::vector<float3> badVerts{ { std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f } };
	CHECK_FALSE(OverlapsSubcellXY(badVerts, crossingTransform, 0, 0, 4096));

	const auto w4k = SubcellExteriorCellWindow(1, -2, 4096, 1);
	CHECK(w4k.minCellX == 0);
	CHECK(w4k.maxCellX == 2);
	CHECK(w4k.minCellY == -3);
	CHECK(w4k.maxCellY == -1);

	const auto w8k = SubcellExteriorCellWindow(0, 0, 8192, 0);
	CHECK(w8k.minCellX == 0);
	CHECK(w8k.maxCellX == 1);
	CHECK(w8k.minCellY == 0);
	CHECK(w8k.maxCellY == 1);

	const uint64_t id0 = MakeShapeIdentity(0x00012345u, 0u);
	const uint64_t id1 = MakeShapeIdentity(0x00012345u, 1u);
	const uint64_t id2 = MakeShapeIdentity(0x00012346u, 0u);
	CHECK(id0 == 0xd2e016da316f1915ull);
	CHECK(id0 != id1);
	CHECK(id0 != id2);
}

TEST_CASE("FNV identity hashing preserves byte order", "[dx12][scene-prep]")
{
	uint64_t hash = Util::kFnv1a64Basis;
	Util::AppendFnv1a64LittleEndian(hash, uint32_t{ 0x12345678 });
	CHECK(hash == 0xcccfd053e47c3365ull);
	uint64_t bytes = Util::kFnv1a64Basis;
	for (const uint8_t byte : { 0x78, 0x56, 0x34, 0x12 })
		Util::AppendFnv1a64Byte(bytes, byte);
	CHECK(hash == bytes);
	CHECK(Util::Fnv1a64("hello") == 0xa430d84680aabd0bull);
	CHECK(Util::Fnv1a64("llo", Util::Fnv1a64("he")) == Util::Fnv1a64("hello"));
}

TEST_CASE("Native caster source requires matching mesh and transform", "[dx12][shadow]")
{
	DX12::CasterSource source{ 1, 2, 3, 12, 18, 16, 0 };
	std::array<float, 12> transform{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
	CHECK(DX12::SameCasterSource(source, source, transform, transform));
	auto changed = source;
	changed.indices = 4;
	CHECK_FALSE(DX12::SameCasterSource(source, changed, transform, transform));
	changed = source;
	changed.firstIndex = 3;
	CHECK_FALSE(DX12::SameCasterSource(changed, changed, transform, transform));
	auto moved = transform;
	moved[3] = 0.25f;
	CHECK_FALSE(DX12::SameCasterSource(source, source, transform, moved));
	CHECK_FALSE(DX12::SameCasterSource({}, source, transform, transform));
}

TEST_CASE("Meshes share a content key only when vertices and indices match", "[dx12][acceleration]")
{
	const std::array<float, 9> positions{ 0, 0, 0, 1, 0, 0, 0, 1, 0 };
	const std::array<uint32_t, 3> indices{ 0, 1, 2 }, flipped{ 0, 2, 1 };
	const auto key = [](const std::array<float, 9>& p, const std::array<uint32_t, 3>& i) {
		return DX12::MeshKey(std::as_bytes(std::span(p)), std::as_bytes(std::span(i)));
	};
	const auto copy = positions;
	auto moved = positions;
	moved[3] = 2;

	CHECK(key(positions, indices) == key(copy, indices));
	CHECK_FALSE(key(positions, indices) == key(positions, flipped));
	CHECK_FALSE(key(positions, indices) == key(moved, indices));
}

TEST_CASE("Preparation memory reuses a reading but never refuses on a stale one", "[dx12][scene-prep]")
{
	DX12::MemoryHeadroom headroom;
	uint64_t free = 100;
	unsigned reads = 0;
	const auto read = [&] { ++reads; return free; };

	REQUIRE(headroom.Reserve(40, 1, read));
	REQUIRE(headroom.Reserve(40, 2, read));
	CHECK(reads == 1);

	SECTION("a released allocation stays charged until the next reading")
	{
		headroom.Release(80);
		CHECK(headroom.Available(0, 3, read) == 20);
		free = 30;
		CHECK(headroom.Available(0, 1 + DX12::MemoryHeadroom::kReadingLifetimeMs, read) == 30);
		CHECK(reads == 2);
	}
	SECTION("a request beyond the reading reads again before it is refused")
	{
		CHECK_FALSE(headroom.Reserve(30, 3, read));
		free = 120;
		CHECK(headroom.Reserve(30, 3, read));
		CHECK(reads == 3);
	}
	SECTION("in-flight allocations above the free memory leave nothing")
	{
		free = 50;
		CHECK(headroom.Available(0, 100, read) == 0);
		free = 90;
		CHECK(headroom.Available(0, 101, read) == 10);
	}
}

TEST_CASE("Placement sweep resumes across runtime, resident and predictive groups", "[dx12][scene-prep]")
{
	struct Shape
	{
		DX12::ReferencePlacement source;
	};
	struct Observation
	{
		const Shape* shape;
	};
	struct Tile
	{
		std::vector<const Shape*> shapes;
		std::shared_ptr<const std::vector<Shape>> alphaInputs{};
		size_t alphaCursor = 0;
	};
	struct Grid
	{
		std::vector<Observation> runtimeShapes;
		std::array<std::shared_ptr<Tile>, 2> resident;
		std::array<std::shared_ptr<Tile>, 1> predictiveResident;
	};

	const Shape a{ { 1, { 1.0f } } }, b{ { 2, { 2.0f } } }, c{ { 3, { 3.0f } } }, none{};
	Grid grid{};
	grid.runtimeShapes = { { &a }, { &a } };
	grid.resident[1] = std::make_shared<Tile>(Tile{ { &none, nullptr, &b } });
	grid.predictiveResident[0] = std::make_shared<Tile>(Tile{ { &c } });
	std::vector<uint32_t> visited;
	DX12::PlacementCursor cursor;
	const auto sweep = [&](size_t shapes, size_t visits) {
		visited.clear();
		DX12::SweepPlacements(cursor, grid, shapes, visits, [&](const DX12::ReferencePlacement& placement) {
			visited.push_back(placement.formID);
		});
	};
	sweep(64, 64);
	CHECK(visited == std::vector<uint32_t>{ 1, 2, 3 });
	sweep(64, 2);
	CHECK(visited == std::vector<uint32_t>{ 1, 2 });
	sweep(64, 2);
	CHECK(visited == std::vector<uint32_t>{ 3, 1 });
	sweep(1, 1);
	CHECK(visited == std::vector<uint32_t>{ 2 });
	cursor = { 99, 99 };
	sweep(2, 64);
	CHECK(visited == std::vector<uint32_t>{ 1 });
	sweep(2, 64);
	CHECK(visited.empty());
	grid.resident[1].reset();
	sweep(64, 64);
	CHECK(visited == std::vector<uint32_t>{ 3, 1 });
	grid.predictiveResident[0]->alphaInputs = std::make_shared<const std::vector<Shape>>(std::vector{ a, b });
	grid.predictiveResident[0]->alphaCursor = 1;
	cursor = { 3, 0 };
	sweep(1, 1);
	CHECK(visited == std::vector<uint32_t>{ 3 });
	sweep(1, 1);
	CHECK(visited == std::vector<uint32_t>{ 2 });
	grid = {};
	sweep(64, 64);
	CHECK(visited.empty());
}

TEST_CASE("Placement revalidation tolerates drift without weakening eviction identity", "[dx12][scene-prep]")
{
	const DX12::ReferencePlacement captured{ 1, { 1, 2, 3, 4, 5, 6, 7 } };
	for (size_t i = 0; i < captured.pose.size(); ++i) {
		auto moved = captured;
		moved.pose[i] = std::nextafter(moved.pose[i], std::numeric_limits<float>::infinity());
		CHECK(moved != captured);
		CHECK(captured.MatchesPose(moved));
		moved.pose[i] += 1.0f;
		CHECK_FALSE(captured.MatchesPose(moved));
		moved.pose[i] = std::numeric_limits<float>::quiet_NaN();
		CHECK_FALSE(captured.MatchesPose(moved));
	}
	auto other = captured;
	++other.formID;
	CHECK_FALSE(captured.MatchesPose(other));
}

TEST_CASE("Switch paths reject inactive, missing and replaced branches", "[dx12][scene-prep]")
{
	const DX12::SwitchStep node{ 0, false }, selected{ 1, true };
	CHECK(node.Matches(2, std::nullopt));
	CHECK_FALSE(node.Matches(2, 0));
	CHECK(selected.Matches(2, 1));
	CHECK_FALSE(selected.Matches(2, 0));
	CHECK_FALSE(selected.Matches(2, -1));
	CHECK_FALSE(selected.Matches(1, 1));
	CHECK_FALSE(selected.Matches(2, std::nullopt));

	const DX12::ReferencePlacement base{ 1, {} };
	const auto branch = base.WithSwitchPath(std::make_shared<const std::vector<DX12::SwitchStep>>(
		std::vector{ node, selected }));
	CHECK(base.MatchesPose(branch));
	CHECK(base != branch);
	CHECK(branch == base.WithSwitchPath(branch.switchPath));
	CHECK(branch == base.WithSwitchPath(std::make_shared<const std::vector<DX12::SwitchStep>>(*branch.switchPath)));
	CHECK(branch != base.WithSwitchPath(std::make_shared<const std::vector<DX12::SwitchStep>>(
						std::vector{ node, DX12::SwitchStep{ 0, true } })));
}
