#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "Features/ScreenSpacePhysicalParticles/Actors/CoatingUnwrap.h"

#include <catch2/catch_test_macros.hpp>

namespace Coating = ScreenSpacePhysicalParticles::CoatingUnwrap;

namespace
{
	std::array<float, 2> UV(const Coating::Triangle& t, const std::array<float, 3>& p)
	{
		std::array<float, 2> uv{ t.u[3], t.v[3] };
		for (int i = 0; i < 3; ++i) {
			uv[0] += t.u[i] * p[i];
			uv[1] += t.v[i] * p[i];
		}
		return uv;
	}

	template <class T>
	void Write(std::vector<std::byte>& buffer, size_t offset, const T& value)
	{
		std::memcpy(buffer.data() + offset, &value, sizeof(value));
	}
}

TEST_CASE("Coating vertices of a head take positions from its dynamic data", "[sspp][coating]")
{
	// Vanilla head layout: UV at 0, colour at 4, skinning at 8, no position.
	constexpr std::uint32_t stride = 20;
	const std::vector<std::array<float, 3>> positions{ { 1, 2, 3 }, { 4, 5, 6 }, { 7, 8, 9 } };
	const std::array<std::uint32_t, 3> uvs{ 0x11112222, 0x33334444, 0x55556666 };
	std::vector<std::byte> buffer(stride * positions.size(), std::byte{ 0xCD });
	for (size_t i = 0; i < uvs.size(); ++i)
		Write(buffer, i * stride, uvs[i]);
	Coating::VertexSource source{ buffer, 0, stride, 0, 0, positions };
	for (size_t i = 0; i < positions.size(); ++i) {
		const auto vertex = Coating::ReadVertex(source, static_cast<std::int64_t>(i));
		REQUIRE(vertex);
		CHECK(vertex->position == positions[i]);
		CHECK(vertex->materialUV == uvs[i]);
	}
	CHECK_FALSE(Coating::ReadVertex(source, -1));
	CHECK_FALSE(Coating::ReadVertex(source, 3));
	source.dynamicPositions = source.dynamicPositions.first(2);
	CHECK_FALSE(Coating::ReadVertex(source, 2));
	source.dynamicPositions = {};
	CHECK_FALSE(Coating::ReadVertex(source, 0));
}

TEST_CASE("Coating vertices of a body take positions from the vertex buffer", "[sspp][coating]")
{
	constexpr std::uint32_t uv = 0x3C003800;
	const std::array<float, 3> position{ 1, -2, .5f };
	const std::array<std::uint16_t, 3> halfPosition{ 0x3C00, 0xC000, 0x3800 };
	for (const std::uint32_t positionBytes : { 16U, 8U }) {
		const std::uint32_t stride = positionBytes + 12, offset = 4;
		std::vector<std::byte> buffer(offset + stride * 2);
		if (positionBytes == 16)
			Write(buffer, offset + stride, position);
		else
			Write(buffer, offset + stride, halfPosition);
		Write(buffer, offset + stride + positionBytes, uv);
		const Coating::VertexSource source{ buffer, offset, stride, positionBytes, positionBytes, {} };
		const auto vertex = Coating::ReadVertex(source, 1);
		REQUIRE(vertex);
		CHECK(vertex->position == position);
		CHECK(vertex->materialUV == uv);
		CHECK_FALSE(Coating::ReadVertex(source, -1));
		CHECK_FALSE(Coating::ReadVertex(source, 2));
	}
}

TEST_CASE("Coating unwrap separates coincident layers and orders its charts", "[sspp][coating]")
{
	Coating::Mesh plane{ { { 0, 0, 0 }, { 10, 0, 0 }, { 10, 10, 0 }, { 0, 10, 0 } }, { 0, 1, 2, 0, 2, 3 } };
	std::vector<Coating::Mesh> input{ plane, plane };
	const auto result = Coating::Generate(input);
	REQUIRE(result.size() == 2);
	REQUIRE(result[0].size() == 2);
	REQUIRE(result[1].size() == 2);
	const auto a = UV(result[0][0], { 7, 3, 0 }), b = UV(result[1][0], { 7, 3, 0 });
	CHECK(std::hypot(a[0] - b[0], a[1] - b[1]) > .05f);
	for (size_t m = 0; m < input.size(); ++m) {
		for (size_t t = 0; t < result[m].size(); ++t) {
			std::array<float, 3> p{};
			std::array<float, 2> expected{};
			const float weights[]{ .2f, .3f, .5f };
			for (int k = 0; k < 3; ++k) {
				const auto& v = input[m].positions[input[m].indices[t * 3 + k]];
				const auto uv = UV(result[m][t], v);
				for (int c = 0; c < 2; ++c) {
					CHECK(uv[c] >= 0);
					CHECK(uv[c] <= 1);
					expected[c] += weights[k] * uv[c];
				}
				for (int c = 0; c < 3; ++c)
					p[c] += weights[k] * v[c];
			}
			const auto actual = UV(result[m][t], p);
			CHECK(std::abs(actual[0] - expected[0]) < 1e-5);
			CHECK(std::abs(actual[1] - expected[1]) < 1e-5);
		}
	}
	for (const auto& triangles : result) {
		const auto x = UV(triangles[0], { 4, 4, 0 }), y = UV(triangles[1], { 4, 4, 0 });
		CHECK(std::hypot(x[0] - y[0], x[1] - y[1]) < 1e-5);
	}
}

TEST_CASE("Coating unwrap charts closed shells without atlas overlap", "[sspp][coating]")
{
	Coating::Mesh cube{ { { -2, -2, -2 }, { 2, -2, -2 }, { 2, 2, -2 }, { -2, 2, -2 }, { -2, -2, 2 }, { 2, -2, 2 }, { 2, 2, 2 }, { -2, 2, 2 } },
		{ 0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4, 3, 7, 6, 3, 6, 2, 0, 4, 7, 0, 7, 3, 1, 2, 6, 1, 6, 5 } };
	const auto shells = Coating::Generate({ cube, cube });
	REQUIRE(shells.size() == 2);
	std::vector<unsigned> occupancy(128 * 128);
	for (const auto& shell : shells) {
		for (size_t t = 0; t < shell.size(); ++t) {
			const auto a = UV(shell[t], cube.positions[cube.indices[t * 3]]);
			const auto b = UV(shell[t], cube.positions[cube.indices[t * 3 + 1]]);
			const auto c = UV(shell[t], cube.positions[cube.indices[t * 3 + 2]]);
			const float determinant = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
			CHECK(std::abs(determinant) > 1e-8);
			for (int y = 0; y < 128; ++y)
				for (int x = 0; x < 128; ++x) {
					const float px = (x + .5f) / 128 - a[0], py = (y + .5f) / 128 - a[1];
					const float u = (px * (c[1] - a[1]) - py * (c[0] - a[0])) / determinant;
					const float v = ((b[0] - a[0]) * py - (b[1] - a[1]) * px) / determinant;
					if (u > 1e-5 && v > 1e-5 && u + v < 1 - 1e-5)
						CHECK(++occupancy[y * 128 + x] == 1);
				}
		}
	}
}

TEST_CASE("Coating unwrap preserves world scale and rejects invalid input", "[sspp][coating]")
{
	Coating::Mesh plane{ { { 0, 0, 0 }, { 10, 0, 0 }, { 10, 10, 0 }, { 0, 10, 0 } }, { 0, 1, 2, 0, 2, 3 } };
	std::array<float, 2> originalSize{}, largerSize{};
	auto original = Coating::Generate({ plane }, &originalSize);
	auto larger = plane;
	for (auto& position : larger.positions)
		for (auto& component : position)
			component *= 2;
	auto scaled = Coating::Generate({ larger }, &largerSize);
	REQUIRE_FALSE(original.empty());
	REQUIRE_FALSE(scaled.empty());
	for (int axis = 0; axis < 2; ++axis)
		CHECK(std::abs(largerSize[axis] / originalSize[axis] - 2) < .02f);
	CHECK(std::abs(.25f * largerSize[0] - .5f * originalSize[0]) < .01f);
	std::vector<Coating::Mesh> input{ plane, plane };
	input[0].indices[0] = 99;
	CHECK(Coating::Generate(input).empty());
	CHECK(Coating::Generate({}).empty());
}
