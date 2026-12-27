#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace Util
{
	inline constexpr uint64_t kFnv1a64Basis = 14695981039346656037ull;
	inline constexpr uint64_t kFnv1a64Prime = 1099511628211ull;

	/** @brief Appends one byte to an FNV-1a 64-bit hash. */
	constexpr void AppendFnv1a64Byte(uint64_t& hash, uint8_t value) noexcept
	{
		hash = (hash ^ value) * kFnv1a64Prime;
	}

	/** @brief 64-bit FNV-1a of text bytes, optionally continuing a previous hash. */
	[[nodiscard]] constexpr std::uint64_t Fnv1a64(std::string_view a_text, std::uint64_t a_seed = kFnv1a64Basis) noexcept
	{
		for (const char c : a_text)
			AppendFnv1a64Byte(a_seed, static_cast<unsigned char>(c));
		return a_seed;
	}

	/** @brief Appends an unsigned integer in little-endian byte order. */
	template <std::unsigned_integral UInt>
	constexpr void AppendFnv1a64LittleEndian(uint64_t& hash, UInt value) noexcept
	{
		for (size_t i = 0; i < sizeof(UInt); ++i)
			AppendFnv1a64Byte(hash, static_cast<uint8_t>(value >> (i * 8)));
	}

	/** @brief Mixes value into signature, boost::hash_combine style. */
	inline void CombineHash(std::size_t& signature, std::size_t value) noexcept
	{
		signature ^= value + 0x9E3779B9u + (signature << 6) + (signature >> 2);
	}

	/** @brief Repeatable random number from 0 to 1 for a seed and a salt, e.g. one roll per in-game day. */
	inline float Random01(std::uint32_t seed, std::uint32_t salt = 0) noexcept
	{
		std::uint32_t x = seed * 747796405u + salt * 2891336453u;
		x ^= x >> 16;
		x *= 0x7feb352du;
		x ^= x >> 15;
		x *= 0x846ca68bu;
		x ^= x >> 16;
		return static_cast<float>(x & 0xFFFFFF) / static_cast<float>(0x1000000);
	}
}
