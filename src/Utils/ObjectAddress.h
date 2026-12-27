#pragma once

#include <cstdint>

namespace Util
{
	/** @brief Checks pointer alignment and the Windows x64 user address range, without dereferencing the object. */
	[[nodiscard]] constexpr bool IsPlausibleObjectAddress(std::uintptr_t raw) noexcept
	{
		constexpr std::uintptr_t kFirstUserAddress = 0x10000;
		constexpr std::uintptr_t kUserAddressLimit = 0x0000800000000000ull;
		return raw >= kFirstUserAddress && raw < kUserAddressLimit && raw % alignof(void*) == 0;
	}
}
