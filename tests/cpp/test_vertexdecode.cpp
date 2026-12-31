#include "Utils/VertexDecode.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <cstring>

TEST_CASE("DecodeVertexPosition reads full-precision positions", "[vertexdecode]")
{
	const std::array<float, 4> vertex{ 1.0f, -2.0f, 3.0f, 99.0f };
	const auto position = Util::DecodeVertexPosition(reinterpret_cast<const std::uint8_t*>(vertex.data()), false);

	REQUIRE(position[0] == Catch::Approx(1.0f));
	REQUIRE(position[1] == Catch::Approx(-2.0f));
	REQUIRE(position[2] == Catch::Approx(3.0f));
}

TEST_CASE("DecodeVertexPosition reads half-precision positions", "[vertexdecode]")
{
	constexpr std::uint16_t kHalfOnePointFive = 0x3E00;
	constexpr std::uint16_t kHalfMinusTwo = 0xC000;
	constexpr std::uint16_t kHalfTwo = 0x4000;
	const std::array<std::uint16_t, 3> halves{ kHalfOnePointFive, kHalfMinusTwo, kHalfTwo };
	std::array<std::uint8_t, 16> vertex{};
	std::memcpy(vertex.data(), halves.data(), sizeof(halves));

	const auto position = Util::DecodeVertexPosition(vertex.data(), true);
	REQUIRE(position[0] == Catch::Approx(1.5f));
	REQUIRE(position[1] == Catch::Approx(-2.0f));
	REQUIRE(position[2] == Catch::Approx(2.0f));
}
